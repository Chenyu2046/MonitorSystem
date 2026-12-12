param(
    [Parameter(Mandatory = $true)] [ValidateSet('Legacy', 'Sharded')]
    [string]$Architecture,
    [Parameter(Mandatory = $true)] [string]$RepositoryPath,
    [Parameter(Mandatory = $true)] [string]$EvidencePath,
    [Parameter(Mandatory = $true)] [ValidateRange(1, 1000)] [int]$Workers,
    [ValidateRange(1, 3600)] [int]$DurationSeconds = 60,
    [ValidateRange(10, 60000)] [int]$IntervalMs = 1000,
    [ValidateRange(30, 3600)] [int]$DrainTimeoutSeconds = 180,
    [switch]$StaggerStart,
    [Parameter(Mandatory = $true)] [ValidatePattern('^[a-zA-Z0-9][a-zA-Z0-9-]{0,63}$')] [string]$RunId,
    [ValidatePattern('^[0-9a-fA-F]{40}$')] [string]$ExpectedCommit
)

$ErrorActionPreference = 'Stop'
# Compose and the load generator use native exit codes (the latter can return 2 for backpressure).
$PSNativeCommandUseErrorActionPreference = $false
$RepositoryPath = (Resolve-Path -LiteralPath $RepositoryPath).Path
$EvidencePath = [IO.Path]::GetFullPath($EvidencePath)
$ComposePath = Join-Path $RepositoryPath 'docker-compose.benchmark.yml'
$ResultDir = Join-Path $RepositoryPath 'benchmark/results'
$RawCsvPath = Join-Path $ResultDir "$RunId.csv"
$EvidenceCsvPath = Join-Path $EvidencePath 'result.csv'
$ResourcePath = Join-Path $EvidencePath 'resource.csv'
$StatsPath = Join-Path $EvidencePath 'manager-stats.txt'
$SummaryPath = Join-Path $EvidencePath 'summary.txt'
$LoadgenLogPath = Join-Path $EvidencePath 'loadgen.log'
$Project = "manager-ab-$RunId".ToLowerInvariant()

if ((Test-Path -LiteralPath $RawCsvPath) -or
    ((Test-Path -LiteralPath $EvidencePath) -and (Get-ChildItem -LiteralPath $EvidencePath -Force | Select-Object -First 1))) {
    throw 'Use a new RunId and an empty EvidencePath to avoid mixing observations.'
}

# Architecture is a reporting label: the worktree supplied by RepositoryPath is what Compose builds.
$gitRevision = & git -C $RepositoryPath rev-parse --verify HEAD
if ($LASTEXITCODE -ne 0 -or "$gitRevision" -notmatch '^[0-9a-f]{40}$') {
    throw 'RepositoryPath must point to a Git checkout.'
}
$worktreeChanges = @(& git -C $RepositoryPath status --porcelain)
if ($LASTEXITCODE -ne 0) { throw 'Unable to verify the Git worktree.' }
$worktreeDirty = $worktreeChanges.Count -gt 0
if ($ExpectedCommit -and ($gitRevision -ne $ExpectedCommit -or $worktreeDirty)) {
    throw "Expected a clean checkout at $ExpectedCommit; found $gitRevision (dirty=$worktreeDirty)."
}
New-Item -ItemType Directory -Force -Path $ResultDir, $EvidencePath | Out-Null
$worktreeChanges | Set-Content -LiteralPath (Join-Path $EvidencePath 'git-status.txt') -Encoding utf8

function Invoke-Compose([string[]]$Arguments) {
    & docker compose -p $Project -f $ComposePath @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "docker compose failed: $($Arguments -join ' ')"
    }
}

function Get-ContainerId([string]$Service) {
    $output = @(& docker compose -p $Project -f $ComposePath ps -q $Service)
    if ($LASTEXITCODE -ne 0 -or $output.Count -ne 1 -or -not $output[0]) {
        throw "Expected one running container for service $Service."
    }
    return $output[0].Trim()
}

function Get-DbRows([string]$Prefix) {
    $output = & docker compose -p $Project -f $ComposePath exec -T mysql `
        mysql -N -s -ubenchmark -pbenchmark_only_password monitor_db `
        -e "SELECT COUNT(*) FROM server_performance WHERE server_name LIKE '$Prefix%';"
    if ($LASTEXITCODE -ne 0) { throw 'MySQL row-count query failed.' }
    $number = $output | Where-Object { $_ -match '^\s*\d+\s*$' } | Select-Object -Last 1
    if (-not $number) { throw "MySQL row-count output was not numeric: $output" }
    return [int]$number.Trim()
}

function Wait-MySqlReady {
    $deadline = (Get-Date).AddMinutes(3)
    do {
        $result = & docker compose -p $Project -f $ComposePath exec -T mysql `
            mysql -N -s -ubenchmark -pbenchmark_only_password monitor_db -e 'SELECT 1' 2>$null
        if ($LASTEXITCODE -eq 0 -and ($result | Where-Object { $_ -match '^\s*1\s*$' })) {
            return
        }
        Start-Sleep -Seconds 2
    } while ((Get-Date) -lt $deadline)
    throw 'MySQL did not accept a readiness query within three minutes.'
}

function Get-Percentile([object[]]$Rows, [double]$Percentile) {
    $latencies = @($Rows | Where-Object { $_.success -eq '1' } |
        ForEach-Object { [int64]$_.latency_us } | Sort-Object)
    if ($latencies.Count -eq 0) { return 'N/A' }
    $index = [Math]::Ceiling($latencies.Count * $Percentile) - 1
    return $latencies[[Math]::Min($index, $latencies.Count - 1)]
}

function Get-ResourceSummary([object[]]$Rows, [string]$Pattern) {
    $matched = @($Rows | Where-Object { $_.container -match $Pattern })
    $invariant = [Globalization.CultureInfo]::InvariantCulture
    $cpu = @($matched | ForEach-Object {
        if ($_.cpu_percent -match '^\d+(\.\d+)?$') { [double]::Parse($_.cpu_percent, $invariant) }
    })
    $memory = @($matched | ForEach-Object {
        $match = [regex]::Match($_.memory_usage, '^(\d+(?:\.\d+)?)\s*(B|KiB|MiB|GiB)\s*/')
        if ($match.Success) {
            $value = [double]::Parse($match.Groups[1].Value, $invariant)
            switch ($match.Groups[2].Value) {
                'B' { $value / 1MB }
                'KiB' { $value / 1024 }
                'MiB' { $value }
                'GiB' { $value * 1024 }
            }
        }
    })
    return @{
        cpu_avg = if ($cpu.Count) { [Math]::Round(($cpu | Measure-Object -Average).Average, 2) } else { 'N/A' }
        cpu_peak = if ($cpu.Count) { [Math]::Round(($cpu | Measure-Object -Maximum).Maximum, 2) } else { 'N/A' }
        memory_avg_mib = if ($memory.Count) { [Math]::Round(($memory | Measure-Object -Average).Average, 2) } else { 'N/A' }
        memory_peak_mib = if ($memory.Count) { [Math]::Round(($memory | Measure-Object -Maximum).Maximum, 2) } else { 'N/A' }
    }
}

function Read-ProcessingStats([string]$Logs) {
    $fields = @(
        'accepted', 'queue_full', 'processed', 'persistence_tasks', 'persistence_failed',
        'persistence_rejected', 'queue_delay_samples', 'queue_delay_total_us',
        'max_queue_delay_us', 'max_shard_queue_depth', 'max_shard_queue_bytes',
        'max_persistence_queue_depth', 'max_persistence_queue_bytes'
    )
    $record = @{}
    foreach ($key in $fields) { $record[$key] = 'N/A' }
    $record.queue_delay_mean_us = 'N/A'
    $record.found = $false
    # A Compose log prefix and future counters are irrelevant. Parse the final emitted record.
    $line = [regex]::Matches($Logs, '(?m)\bprocessing_stats[ \t]+([^\r\n]+)') | Select-Object -Last 1
    if (-not $line) { return $record }
    foreach ($pair in [regex]::Matches($line.Groups[1].Value, '(?:^|\s)([a-z_]+)=(\d+)(?=\s|$)')) {
        $key = $pair.Groups[1].Value
        [long]$value = 0
        if ($key -in $fields -and [long]::TryParse($pair.Groups[2].Value, [ref]$value)) {
            $record[$key] = $value
        }
    }
    $record.found = $record.accepted -ne 'N/A' -and $record.queue_full -ne 'N/A'
    if ($record.queue_delay_samples -ne 'N/A' -and $record.queue_delay_total_us -ne 'N/A') {
        if ($record.queue_delay_samples -gt 0) {
            $record.queue_delay_mean_us = [Math]::Round($record.queue_delay_total_us / $record.queue_delay_samples, 2)
        } else {
            $record.queue_delay_mean_us = 0
        }
    }
    return $record
}

function Get-LoadResult([object[]]$Rows, [int]$ExitCode, [int64]$PlannedRows, [object]$QueueFull) {
    if ($Rows.Count -ne $PlannedRows) { return 'completed sample count does not match the scheduled count' }
    $success = @($Rows | Where-Object { $_.success -eq '1' -and $_.status_code -eq '0' }).Count
    $rejected = @($Rows | Where-Object { $_.success -eq '0' -and $_.status_code -eq '8' }).Count
    if ($ExitCode -eq 0 -and $success -eq $Rows.Count) { return 'PASS' }
    if ($ExitCode -eq 2 -and $rejected -gt 0 -and $success + $rejected -eq $Rows.Count -and
        $QueueFull -ne 'N/A' -and [int64]$QueueFull -eq $rejected) { return 'PASS_BACKPRESSURE' }
    return "unexpected load generator result: exit=$ExitCode success=$success resource_exhausted=$rejected"
}

$resourceJob = $null
$managerId = $null
$mysqlId = $null
$benchmarkStart = $null
$loadStart = $null
$loadEnd = $null
$allPersistedTime = $null
$persistedRows = 0
$expectedRows = 0
$managerLogs = ''
$failure = $null
$rows = @()
$totalRows = $successRows = $failedRows = $resourceExhaustedRows = 0
$loadExitCode = 'N/A'
$loadStatus = 'NOT_RUN'
$queueStats = Read-ProcessingStats ''
$managerImageId = $mysqlImageId = 'N/A'
$plannedRows = [int64]$Workers * [int64][Math]::Ceiling(($DurationSeconds * 1000) / $IntervalMs)

try {
    Invoke-Compose @('up', '-d', '--build', 'mysql')
    $mysqlId = Get-ContainerId 'mysql'
    Wait-MySqlReady
    Invoke-Compose @('up', '-d', '--build', 'manager')
    $managerId = Get-ContainerId 'manager'
    $managerImageId = (& docker inspect -f '{{.Image}}' $managerId).Trim()
    $mysqlImageId = (& docker inspect -f '{{.Image}}' $mysqlId).Trim()
    $deadline = (Get-Date).AddMinutes(3)
    do {
        $running = (& docker inspect -f '{{.State.Running}}' $managerId).Trim()
        if ($running -eq 'true') { break }
        Start-Sleep -Seconds 2
    } while ((Get-Date) -lt $deadline)
    if ($running -ne 'true') { throw 'Manager did not become running.' }

    $benchmarkStart = Get-Date
    $resourceJob = Start-Job -ArgumentList @($managerId, $mysqlId) -ScriptBlock {
        param($ManagerId, $MysqlId)
        while ($true) {
            $timestamp = (Get-Date).ToUniversalTime().ToString('o')
            $rows = docker stats --no-stream --format '{{.Name}}|{{.CPUPerc}}|{{.MemUsage}}' $ManagerId $MysqlId 2>$null
            foreach ($row in $rows) {
                $parts = $row -split '\|', 3
                if ($parts.Count -eq 3) {
                    "$timestamp,$($parts[0]),$($parts[1].TrimEnd('%')),$($parts[2])"
                }
            }
            Start-Sleep -Seconds 1
        }
    }

    $loadStart = Get-Date
    $loadArgs = @(
        'run', '--rm', 'loadgen',
        '--workers', $Workers,
        '--duration-seconds', $DurationSeconds,
        '--interval-ms', $IntervalMs,
        '--run-id', $RunId,
        '--output', "/results/$RunId.csv"
    )
    if ($StaggerStart) { $loadArgs += '--stagger-start' }
    $loadOutput = @(& docker compose -p $Project -f $ComposePath @loadArgs 2>&1)
    $loadExitCode = $LASTEXITCODE
    $loadEnd = Get-Date
    $loadOutput | Out-File -LiteralPath $LoadgenLogPath -Encoding utf8
    if (-not (Test-Path -LiteralPath $RawCsvPath)) { throw "Missing result CSV: $RawCsvPath" }

    $rows = @(Import-Csv -LiteralPath $RawCsvPath)
    $totalRows = $rows.Count
    $successRows = @($rows | Where-Object { $_.success -eq '1' }).Count
    $failedRows = $totalRows - $successRows
    $resourceExhaustedRows = @($rows | Where-Object { $_.success -eq '0' -and $_.status_code -eq '8' }).Count
    $expectedRows = $successRows
    $drainDeadline = (Get-Date).AddSeconds($DrainTimeoutSeconds)
    do {
        $persistedRows = Get-DbRows "$RunId-worker-"
        if ($persistedRows -eq $expectedRows) {
            $allPersistedTime = Get-Date
            break
        }
        Start-Sleep -Seconds 1
    } while ((Get-Date) -lt $drainDeadline)
    if ($persistedRows -ne $expectedRows -and -not $failure) {
        $failure = "drain timeout: expected $expectedRows, got $persistedRows"
    }

    if ($resourceJob) {
        Stop-Job -Job $resourceJob -ErrorAction SilentlyContinue
        $resourceRows = @(Receive-Job -Job $resourceJob -ErrorAction SilentlyContinue)
        Remove-Job -Job $resourceJob -Force -ErrorAction SilentlyContinue
        @('timestamp_utc,container,cpu_percent,memory_usage') + $resourceRows |
            Out-File -LiteralPath $ResourcePath -Encoding utf8
        $resourceJob = $null
    }

    Invoke-Compose @('stop', 'manager')
    $managerLogs = (& docker compose -p $Project -f $ComposePath logs manager --no-color | Out-String)
    $managerLogs | Out-File -LiteralPath $StatsPath -Encoding utf8
    $queueStats = Read-ProcessingStats $managerLogs
    $loadStatus = Get-LoadResult $rows $loadExitCode $plannedRows $queueStats.queue_full
    if ($loadStatus -notin @('PASS', 'PASS_BACKPRESSURE') -and -not $failure) { $failure = $loadStatus }
    if ($Architecture -eq 'Sharded' -and -not $queueStats.found -and -not $failure) {
        $failure = 'processing_stats missing required counters'
    }
    if ($queueStats.found -and $queueStats.accepted -ne $successRows -and -not $failure) {
        $failure = "client successful RPC count $successRows differs from Manager accepted count $($queueStats.accepted)"
    }
} catch {
    $failure = $_.Exception.Message
} finally {
    if ($resourceJob) {
        Stop-Job -Job $resourceJob -ErrorAction SilentlyContinue
        $resourceRows = @(Receive-Job -Job $resourceJob -ErrorAction SilentlyContinue)
        Remove-Job -Job $resourceJob -Force -ErrorAction SilentlyContinue
        @('timestamp_utc,container,cpu_percent,memory_usage') + $resourceRows |
            Out-File -LiteralPath $ResourcePath -Encoding utf8
    }
    & docker compose -p $Project -f $ComposePath down --remove-orphans | Out-Null
    if ($LASTEXITCODE -ne 0 -and -not $failure) { $failure = 'Compose cleanup failed.' }
}

$resourceData = @()
if (Test-Path -LiteralPath $ResourcePath) {
    $resourceData = @(Import-Csv -LiteralPath $ResourcePath)
}
$managerResource = Get-ResourceSummary $resourceData '-manager-'
$mysqlResource = Get-ResourceSummary $resourceData '-mysql-'

$totalCompletion = if ($allPersistedTime -and $benchmarkStart) {
    [Math]::Round(($allPersistedTime - $benchmarkStart).TotalSeconds, 3)
} else { 'N/A' }
$loadDuration = if ($loadEnd -and $loadStart) {
    [Math]::Round(($loadEnd - $loadStart).TotalSeconds, 3)
} else { 'N/A' }
$drainDuration = if ($allPersistedTime -and $loadEnd) {
    [Math]::Round(($allPersistedTime - $loadEnd).TotalSeconds, 3)
} else { 'N/A' }
$csvHash = 'N/A'
if (Test-Path -LiteralPath $RawCsvPath) {
    $csvHash = (Get-FileHash -LiteralPath $RawCsvPath -Algorithm SHA256).Hash
    Copy-Item -LiteralPath $RawCsvPath -Destination $EvidenceCsvPath
}
$status = if ($failure) { 'FAIL' } else { $loadStatus }
$summary = @(
    "status=$status"
    "architecture=$Architecture"
    "repository=$RepositoryPath"
    "git_commit=$gitRevision"
    "git_worktree_dirty=$worktreeDirty"
    "manager_image_id=$managerImageId"
    "mysql_image_id=$mysqlImageId"
    "run_id=$RunId"
    "workers=$Workers"
    "duration_seconds=$DurationSeconds"
    "interval_ms=$IntervalMs"
    "arrival_model=$(if ($StaggerStart) { 'stagger_start' } else { 'burst' })"
    "planned_samples=$plannedRows"
    "sent_reports=$totalRows"
    "total_samples=$totalRows"
    "successful_rpc=$successRows"
    "failed_rpc=$failedRows"
    "resource_exhausted_rpc=$resourceExhaustedRows"
    "loadgen_exit_code=$loadExitCode"
    "persisted_rows=$persistedRows"
    "persisted_over_sent_pct=$(if ($totalRows -gt 0) { [Math]::Round(100 * $persistedRows / $totalRows, 3) } else { 'N/A' })"
    "persisted_over_successful_rpc_pct=$(if ($successRows -gt 0) { [Math]::Round(100 * $persistedRows / $successRows, 3) } else { 'N/A' })"
    "load_duration_sec=$loadDuration"
    "drain_duration_sec=$drainDuration"
    "total_completion_sec=$totalCompletion"
    "accepted_reports_per_sec=$(if ($totalCompletion -ne 'N/A') { [Math]::Round($successRows / $totalCompletion, 3) } else { 'N/A' })"
    "processed_reports_per_sec=$(if ($totalCompletion -ne 'N/A' -and $queueStats.processed -ne 'N/A') { [Math]::Round([int64]$queueStats.processed / $totalCompletion, 3) } else { 'N/A' })"
    "persisted_reports_per_sec=$(if ($totalCompletion -ne 'N/A') { [Math]::Round($persistedRows / $totalCompletion, 3) } else { 'N/A' })"
    "rpc_p50_us=$(Get-Percentile $rows 0.50)"
    "rpc_p95_us=$(Get-Percentile $rows 0.95)"
    "rpc_p99_us=$(Get-Percentile $rows 0.99)"
    "accepted=$($queueStats.accepted)"
    "queue_full=$($queueStats.queue_full)"
    "processed=$($queueStats.processed)"
    "persistence_tasks=$($queueStats.persistence_tasks)"
    "persistence_failed=$($queueStats.persistence_failed)"
    "persistence_rejected=$($queueStats.persistence_rejected)"
    "queue_delay_samples=$($queueStats.queue_delay_samples)"
    "queue_delay_total_us=$($queueStats.queue_delay_total_us)"
    "queue_delay_mean_us=$($queueStats.queue_delay_mean_us)"
    "max_queue_delay_us=$($queueStats.max_queue_delay_us)"
    "max_shard_queue_depth=$($queueStats.max_shard_queue_depth)"
    "max_shard_queue_bytes=$($queueStats.max_shard_queue_bytes)"
    "max_persistence_queue_depth=$($queueStats.max_persistence_queue_depth)"
    "max_persistence_queue_bytes=$($queueStats.max_persistence_queue_bytes)"
    "manager_cpu_avg_percent=$($managerResource.cpu_avg)"
    "manager_cpu_peak_percent=$($managerResource.cpu_peak)"
    "manager_container_memory_avg_mib=$($managerResource.memory_avg_mib)"
    "manager_container_memory_peak_mib=$($managerResource.memory_peak_mib)"
    "mysql_cpu_avg_percent=$($mysqlResource.cpu_avg)"
    "mysql_cpu_peak_percent=$($mysqlResource.cpu_peak)"
    "mysql_container_memory_avg_mib=$($mysqlResource.memory_avg_mib)"
    "mysql_container_memory_peak_mib=$($mysqlResource.memory_peak_mib)"
    "container_memory_method=docker_stats_memusage_not_process_rss"
    "result_csv_sha256=$csvHash"
    "failure=$failure"
)
$summary | Out-File -LiteralPath $SummaryPath -Encoding utf8
Get-Content -LiteralPath $SummaryPath
if ($failure) { exit 2 }
