$ErrorActionPreference = 'Stop'
$scriptPath = Join-Path $PSScriptRoot 'run-manager-concurrency-ab.ps1'
$tokens = $parseErrors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($scriptPath, [ref]$tokens, [ref]$parseErrors)
if ($parseErrors.Count) { throw ($parseErrors | Out-String) }
# Load only the pure helpers. Never invoke Docker or run load from unit tests.
$wanted = @('Read-ProcessingStats', 'Get-LoadResult', 'Get-ResourceSummary', 'Get-Percentile')
foreach ($f in $ast.FindAll({ param($node) $node -is [System.Management.Automation.Language.FunctionDefinitionAst] }, $false)) {
    if ($f.Name -in $wanted) { . ([ScriptBlock]::Create($f.Extent.Text)) }
}
function Assert-Equal($Actual, $Expected, $Label) {
    if ($Actual -ne $Expected) { throw "${Label}: expected ${Expected}, got ${Actual}" }
}

$legacy = Read-ProcessingStats 'manager | processing_stats accepted=25 queue_full=0 processed=25 persistence_tasks=25 persistence_rejected=0 queue_delay_samples=25 queue_delay_total_us=1050'
Assert-Equal $legacy.found $true 'legacy record'
Assert-Equal $legacy.persistence_failed 'N/A' 'legacy unknown persistence failures'
Assert-Equal $legacy.queue_delay_mean_us 42 'legacy queue mean'

$logs = @'
manager | processing_stats accepted=1 queue_full=0
manager | processing_stats persistence_failed=1 new_counter=99 queue_full=1 queue_delay_total_us=44 accepted=2 queue_delay_samples=2
'@
$current = Read-ProcessingStats $logs
Assert-Equal $current.found $true 'current reordered record'
Assert-Equal $current.accepted 2 'final record accepted'
Assert-Equal $current.persistence_failed 1 'current persistence failure'
Assert-Equal $current.queue_delay_mean_us 22 'current queue mean'
Assert-Equal (Read-ProcessingStats 'irrelevant log').found $false 'missing summary'
Assert-Equal (Read-ProcessingStats 'processing_stats accepted=3').found $false 'missing queue_full'
Assert-Equal (Read-ProcessingStats 'processing_stats accepted=0 queue_full=0').found $true 'valid zero counters'
$ok = [pscustomobject]@{ success = '1'; status_code = '0'; latency_us = 120 }
$full = [pscustomobject]@{ success = '0'; status_code = '8'; latency_us = 100 }
$unavailable = [pscustomobject]@{ success = '0'; status_code = '14'; latency_us = 100 }
Assert-Equal (Get-LoadResult @($ok) 0 1 'N/A') 'PASS' 'valid all accepted'
Assert-Equal (Get-LoadResult @($ok, $full) 2 2 1) 'PASS_BACKPRESSURE' 'confirmed backpressure'
Assert-Equal ((Get-LoadResult @($ok, $full) 2 2 0) -like 'unexpected*') $true 'reject unconfirmed backpressure'
Assert-Equal ((Get-LoadResult @($ok, $full) 2 2 'N/A') -like 'unexpected*') $true 'reject unknown backpressure'
Assert-Equal ((Get-LoadResult @($ok, $full) 2 3 1) -like 'completed sample count*') $true 'reject partial samples'
Assert-Equal ((Get-LoadResult @($ok, $full, $unavailable) 2 3 1) -like 'unexpected*') $true 'reject mixed errors'
Assert-Equal (Get-Percentile @($full) 0.99) 'N/A' 'no successful latency'
$mem = Get-ResourceSummary @(
    [pscustomobject]@{ container = 's-manager-1'; cpu_percent = '23.75'; memory_usage = '1GiB / 2GiB' },
    [pscustomobject]@{ container = 's-manager-1'; cpu_percent = 'N/A'; memory_usage = '524288B / 2GiB' },
    [pscustomobject]@{ container = 's-manager-1'; cpu_percent = '--'; memory_usage = '--' }
) '-manager-'
Assert-Equal $mem.cpu_avg 23.75 'ignore malformed CPU sample'
Assert-Equal $mem.memory_avg_mib 512.25 'container memory units'
'PASS: manager processing_stats, paired counters, latency, container memory'
