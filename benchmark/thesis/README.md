# KernScope 论文实验：复跑与取证

本目录准备实验工具，不包含新的论文实测结果。数据须来自实际实验。真实 Worker、内核模块/eBPF、双机带宽及 AI 诊断/截图均需在有相应权限的环境验收；本地 fixtures 和模拟 Worker 不得替代。

## 1. 两台机器与开工前验证

- A：真实 Worker 和负载生成；建议 Ubuntu 24.04 x86-64、4 vCPU/8 GiB，装当前内核 headers、clang、bpftool、libbpf 开发包、stress-ng、Flexible I/O Tester (`fio`)、iperf3。
- B：Manager + MySQL 8.0 + Dashboard；Docker Compose、Node.js >=18、iperf3。两机走专用内网，时间需同步；没有专用网络不运行双机压力测试。不要对公网开放 MySQL、gRPC 或 Dashboard。两台均记录 commit 与运行环境，不要提交证据、IP、token 或原始响应。
- 每台创建自己的私有证据目录：`umask 077; EVIDENCE="$(mktemp -d "$HOME/kernscope-evidence.XXXXXX")"`。在仓库根目录运行 `python3 benchmark/thesis/preflight.py --role worker --require-network --out "$EVIDENCE/worker-host.json"`；B 把 role 改为 manager、文件名改为 manager-host。Worker 首次运行可先记录缺失项，加载设备后另存一份验收记录。preflight 不证明 attach、网络或落库成功。

B 先在**专用测试机**用默认 Compose 私有容器网络；确认已通过安全组限制只允许 A，然后可用以下覆盖配置把 Manager 绑定到 B 自己的隔离内网 IPv4 和 loopback（不要填公网或 `0.0.0.0`）：

```bash
export KERNSCOPE_LAB_PRIVATE_BIND='填 B 实验内网 IP'
docker compose -p kernscope-thesis -f docker-compose.benchmark.yml \
  -f benchmark/thesis/compose.lab.yml up -d --build --wait mysql manager
npm --prefix web_dashboard_example ci
HOST=127.0.0.1 MANAGER_ADDRESS=127.0.0.1:50051 npm --prefix web_dashboard_example start
```

自动 DeepSeek 分析可能在 BFF 检测到新事件后触发。未获准调用时，请用**未配置 DeepSeek 环境变量和本机保存配置**的专用账户启动 Dashboard。只通过已有的受控 SSH 转发或本地浏览器打开 Dashboard，不对公网开放 3000。

A 使用目标内核重新编译 Worker 和模块，别复用其他内核的 `.ko`：

```bash
cmake -S . -B build-thesis -DENABLE_EBPF=ON -DBUILD_MANAGER=OFF -DBUILD_BENCHMARK=OFF
cmake --build build-thesis --target worker -j 2
# 只在专用实验 VM，先复核内核 headers、签名策略和可加载权限
bash worker/scripts/load_modules.sh compile
sudo bash worker/scripts/load_modules.sh load
test -c /dev/cpu_stat_monitor && test -c /dev/cpu_softirq_monitor
```

确认 Worker 真启动、B 的 `QueryPerformance` 能查到同一台 A 的真实样本且 MySQL 有对应记录。验证两个方向内网带宽时，在 B 用 `iperf3 -s -B <B实验内网IPv4> -1`（每次重启服务端），A 跑有限时长的 iperf3 正向和 `-R` 反向，把两个 JSON 和命令留档。带宽基线和业务故障注入分开跑，不填厂商标称。

## 2. 探针对照与故障注入

在 A 启动真实 Worker，输出保留到证据目录。不要并行运行两组 Worker，更不要并行跑多个负载。

```bash
sudo env KERNSCOPE_DIAGNOSTIC_LOG=1 MONITOR_PERF_TRACE=1 \
  KERNSCOPE_PROBE_MODE=adaptive KERNSCOPE_BENCH_DISABLE_STACK_PROFILING=1 \
  KERNSCOPE_NORMAL_INTERVAL_MS=1000 KERNSCOPE_SUSPECT_INTERVAL_MS=1000 \
  KERNSCOPE_DIAGNOSTIC_INTERVAL_MS=1000 \
  ./build-thesis/worker/worker '<B实验内网IPv4>:50051' 1 > "$EVIDENCE/worker.log" 2>&1
```

在另一个终端取真实 Worker PID（不是 sudo PID），运行：

```bash
python3 benchmark/thesis/workload.py --lab --worker-pid "$WORKER_PID" \
  --scenario normal --mode adaptive --baseline 30 --fault 60 --recovery 90 \
  --out "$EVIDENCE/adaptive-normal-01"
```

`--mode` 是记录标签，不改变 Worker 策略。实际通过环境变量切换 `adaptive` 和 `always-on`，各重启并保存启动日志。空闲和同一档加压负载两组各做至少 3 次；交替顺序，统一窗口、采样节奏和日志配置。Always-on 指三类诊断探针 TCP/块 I/O/调度常驻且同样采样，不等同于永远开栈采样。两组用 `KERNSCOPE_BENCH_DISABLE_STACK_PROFILING=1` 隔离三探针对照。必须看到三类探针实际 attached；空闲 adaptive 的 probes_ready 不代表探针已成功挂载。确认预热后再采；比较相同 phase 的 `summary.json`，100% CPU 表示一个逻辑核。

另起一组**诊断实验**，恢复默认栈 profiling（不传禁用变量）和真实自适应采样设置，只开 `KERNSCOPE_DIAGNOSTIC_LOG=1 MONITOR_PERF_TRACE=1`。先跑 `normal` 再跑 `cpu`，核对时间线，再跑 `memory`、`disk`、`network`。每轮使用新目录。磁盘必须设置 `--fio-dir` 指向专用测试盘目录；网络须用 `--iperf-peer` 指向已授权的 RFC1918 地址，B 侧先起绑定内网的 iperf3 服务端。不要为了让状态变化好看而删掉未触发、误报或异常退出的记录。工具只知负载实际运行了多久，不保证已达到导致故障的强度。

## 3. 对同一轮样本评分、诊断与截图

把 A 的试验数据及 Worker 日志复制到 B 的私有证据目录（保留完整 UTC 时间线）。B 上跑 `report.py`，把门槛填成**实验前已经冻结**的值。以下为使用格式，数字仅示例，不是推荐的论文阈值：

```bash
python3 benchmark/thesis/report.py --run "$RUN_DIR" --worker-log "$WORKER_LOG" \
  --host "$SERVER_NAME" --cpu 80 --memory 85 --disk 90 --net-kib-s 90000 \
  --anomaly 0.7 --expected-root CPU_SATURATION
```

`SERVER_NAME` 用 Manager 返回的完整键；`normal` 不传 `--expected-root`，其余可用 `MEMORY_PRESSURE`、`DISK_IO_SATURATION`、`NETWORK_STACK_PRESSURE`。结果比较固定门槛与 Manager 已产出的统计异常分数；仅在 health_valid 的共同有效样本上比较，不把模型预热判成正常。样本数不是事件数；正式汇总保留每轮地面真值、实际触发、告警延迟、样本级和轮次级误报的分母。等恢复窗口和落库完成再导出；若统计模型尚未 ready，或 QueryPerformance 分页截断窗口，不能宣称完整。保存原始 API JSON、评分 CSV、状态与根因摘要。终点没回 NORMAL 时按未观察到处理，不能记为 0。

等选定真实事件关闭且有真实 eBPF 探针证据后，可以从故障窗口中实际达到门槛的样本生成阈值告警：

```bash
python3 benchmark/thesis/threshold_alert.py --run "$RUN_DIR" \
  --incident-id "$INCIDENT_ID" --metric cpu_percent --out "$EVIDENCE/threshold-alert.json"
# 单独确认该事件的证据可以提供给 DeepSeek，以及允许任何可能产生的 API 费用。
# 凭证只从安全的本机环境提供，不要写入命令记录、证据或 Git。
node benchmark/thesis/ai_compare.js --allow-api --alert "$EVIDENCE/threshold-alert.json" \
  --host "$SERVER_NAME" --incident-id "$INCIDENT_ID" --out "$EVIDENCE/deepseek-ab.json"
```

没有适合的真实阈值交叉或探针证据就换一轮，不能编告警。AI 输出用同一模型比较阈值输入与只读工具+内核证据；它是模型的解释，不是 ground truth。在浏览器分别保存总览、单节点趋势、诊断中心三张图；核对同一真实主机、时间窗口、事件 ID，与 CSV/JSON 能对上。截图不得带 key、公开 IP 或无关主机。

## 4. 可选：Manager 并发

沿用 `benchmark/run-manager-concurrency-ab.ps1` 和原 Compose。Legacy/Sharded 用分别确认好的干净工作树和 `-ExpectedCommit <full-sha>`；`-Architecture` 只贴标签。按相同到达模型与时长顺序运行，不把同一 Docker 引擎上的两轮并发混在一起。分别看发送数、已接收、已落库、gRPC P99、queue_full、persistence_failed。预期的队列背压标记为 `PASS_BACKPRESSURE`，旧 aggregate 不把它算作全量通过。容器 MemUsage 不是进程 RSS。Manager 同机 Docker 结果不能代表跨机吞吐。

本地可跑的验证：

```bash
python3 -m unittest discover -s benchmark/thesis -p 'test_*.py'
node --test benchmark/thesis/ai_compare.test.js
pwsh -NoProfile -File benchmark/test-manager-concurrency-parsers.ps1
```

这些测试不使用真实 DeepSeek，不证明目标 VM 的内核权限或故障场景。最后把每轮目录、环境记录、命令参数、版本和截图打包到私有位置。
