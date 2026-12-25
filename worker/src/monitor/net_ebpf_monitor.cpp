/**
 * @file net_ebpf_monitor.cpp
 * @brief 实现 TC/eBPF 网卡流量采集、Per-CPU 汇总和速率计算。
 *
 * 初始化阶段为每个非 loopback 网卡挂载 TC ingress/egress 程序；采集阶段
 * 读取累计计数、与上次快照做差，再按实际时间间隔换算成协议需要的速率。
 */

#include "monitor/net_ebpf_monitor.h"

#include <errno.h>
#include <net/if.h>

#include <cstring>
#include <cstdlib>
#include <utility>
#include <fstream>
#include <iostream>
#include <sstream>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>

#include "monitor_info.pb.h"
#include "monitor/net_monitor.h"

// 包含生成的 skeleton 头文件
#include "monitor/net_stats.skel.h"

namespace monitor {

namespace {

bool ReadProcNetDev(std::vector<NetRawSample>* out) {
  std::ifstream file("/proc/net/dev");
  return file.is_open() && ReadNetDevSnapshot(file, out);
}

bool TcDiagnosticLogEnabled() {
  const char* value = std::getenv("KERNSCOPE_DIAGNOSTIC_LOG");
  return value && std::strcmp(value, "1") == 0;
}

void LogTcCleanup(std::size_t remaining, const char* status) {
  const auto monotonic_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  std::ostringstream line;
  line << "[KernScopeTcCleanup] monotonic_ns=" << monotonic_ns
       << " remaining=" << remaining << " status=" << status << '\n';
  // Failures are important even if experimental diagnostics are disabled.
  std::cerr << line.str() << std::flush;
}

enum bpf_tc_attach_point AttachPoint(detail::TcDirection direction) {
  return direction == detail::TcDirection::kIngress ? BPF_TC_INGRESS
                                                     : BPF_TC_EGRESS;
}

// libbpf 1.5.0 fills handle/priority/prog_id in bpf_tc_attach's opts using
// netlink echo. bpf_tc_detach and bpf_tc_query require a nonzero handle and
// priority; hook_destroy flushes a whole direction or deletes the qdisc.
// https://github.com/libbpf/libbpf/blob/v1.5.0/src/netlink.c
struct LibbpfTcOps {
  int CreateHook(std::uint32_t ifindex) const {
    LIBBPF_OPTS(bpf_tc_hook, hook, .ifindex = static_cast<int>(ifindex),
                .attach_point = BPF_TC_INGRESS);
    return bpf_tc_hook_create(&hook);
  }

  int Attach(int prog_fd, detail::TcFilterRecord* record) const {
    LIBBPF_OPTS(bpf_tc_hook, hook,
                .ifindex = static_cast<int>(record->ifindex),
                .attach_point = AttachPoint(record->direction));
    // Verify the netlink echo against the loaded program's actual ID.
    struct bpf_prog_info info {};
    __u32 info_len = sizeof(info);
    const int info_err = bpf_prog_get_info_by_fd(prog_fd, &info, &info_len);
    if (info_err != 0 || info.id == 0) {
      return info_err != 0 ? info_err : -EIO;
    }

    // Auto-select an unused tuple and never replace an existing TC filter.
    LIBBPF_OPTS(bpf_tc_opts, opts, .prog_fd = prog_fd);
    const int err = bpf_tc_attach(&hook, &opts);
    if (opts.prog_id == info.id && opts.handle != 0 && opts.priority != 0) {
      record->handle = opts.handle;
      record->priority = opts.priority;
      record->program_id = opts.prog_id;
    }
    if (!record->HasIdentity()) {
      // A netlink request may have reached the kernel even when receiving
      // or parsing its reply failed. No usable echo means we cannot prove
      // the exact filter identity, so never claim a fully clean comparison
      // after that failure. Do not query/delete an unowned tuple.
      LogTcCleanup(1, "uncertain");
      return err != 0 ? err : -EIO;
    }
    return err;
  }

  int Query(const detail::TcFilterRecord& record,
            std::uint32_t* current_program_id) const {
    LIBBPF_OPTS(bpf_tc_hook, hook,
                .ifindex = static_cast<int>(record.ifindex),
                .attach_point = AttachPoint(record.direction));
    LIBBPF_OPTS(bpf_tc_opts, opts, .handle = record.handle,
                .priority = record.priority);
    const int err = bpf_tc_query(&hook, &opts);
    if (err == 0) {
      if (opts.handle != record.handle || opts.priority != record.priority ||
          opts.prog_id == 0) {
        return -EIO;
      }
      *current_program_id = opts.prog_id;
    }
    return err;
  }

  int Detach(const detail::TcFilterRecord& record) const {
    LIBBPF_OPTS(bpf_tc_hook, hook,
                .ifindex = static_cast<int>(record.ifindex),
                .attach_point = AttachPoint(record.direction));
    // Do not pass prog_fd/prog_id/flags to bpf_tc_detach: libbpf rejects them.
    LIBBPF_OPTS(bpf_tc_opts, opts, .handle = record.handle,
                .priority = record.priority);
    return bpf_tc_detach(&hook, &opts);
  }
};

}  // namespace

NetEbpfMonitor::NetEbpfMonitor() = default;

NetEbpfMonitor::~NetEbpfMonitor() {
  if (!CleanupEbpf() && skel_) {
    // Destructor is the last retry. Report the unresolved filter cleanup
    // above; free userspace state even when a kernel filter could remain.
    net_stats_bpf__destroy(skel_);
    skel_ = nullptr;
  }
}

bool NetEbpfMonitor::InitEbpf() {
  // Store the skeleton immediately. Init() handles every failure through
  // the same cleanup path, keeping program fds alive while rolling back.
  skel_ = net_stats_bpf__open();
  if (!skel_) {
    std::cerr << "Failed to open BPF skeleton" << std::endl;
    return false;
  }

  const int load_err = net_stats_bpf__load(skel_);
  if (load_err) {
    std::cerr << "Failed to load BPF program: " << strerror(-load_err)
              << std::endl;
    return false;
  }

  map_fd_ = bpf_map__fd(skel_->maps.net_stats_map);
  if (map_fd_ < 0) {
    std::cerr << "Failed to get map fd" << std::endl;
    return false;
  }
  const int possible_cpus = libbpf_num_possible_cpus();
  if (possible_cpus <= 0) {
    std::cerr << "Failed to determine possible CPU count" << std::endl;
    return false;
  }
  per_cpu_stats_.resize(static_cast<size_t>(possible_cpus));

  const auto* stats_map = skel_->maps.net_stats_map;
  if (bpf_map__type(stats_map) != BPF_MAP_TYPE_PERCPU_HASH ||
      bpf_map__key_size(stats_map) != sizeof(std::uint32_t) ||
      bpf_map__value_size(stats_map) != sizeof(NetStats) ||
      bpf_map__max_entries(stats_map) < 64) {
    std::cerr << "Unexpected per-CPU network map layout" << std::endl;
    return false;
  }

  std::vector<NetRawSample> proc_snapshot;
  std::vector<detail::NetInterfaceSample> interfaces;
  if (!ReadProcNetDev(&proc_snapshot) ||
      !detail::ResolveNetDevInterfaces(
          proc_snapshot, detail::ResolveNetworkIfIndex, &interfaces) ||
      interfaces.size() > 64) {
    return false;
  }
  std::vector<std::uint32_t> ifindexes;
  ifindexes.reserve(interfaces.size());
  for (const auto& row : interfaces) ifindexes.push_back(row.ifindex);

  // Create a zero slot for each expected device before attaching any
  // program. This distinguishes a genuinely idle interface from an absent
  // map key later, without overwriting a live counter. User-space update of
  // a per-CPU map supplies one 8-byte-aligned value per possible CPU; the
  // NetStats layout check above and static_assert match its 4*u64 ABI.
  for (const auto ifindex : ifindexes) {
    if (bpf_map_update_elem(map_fd_, &ifindex, per_cpu_stats_.data(),
                            BPF_NOEXIST) != 0) {
      std::cerr << "Failed to initialize per-CPU network counter key"
                << " ifindex=" << ifindex << std::endl;
      return false;
    }
  }

  const int ingress_fd = bpf_program__fd(skel_->progs.tc_ingress);
  const int egress_fd = bpf_program__fd(skel_->progs.tc_egress);
  if (ingress_fd < 0 || egress_fd < 0) {
    return false;
  }

  // No shell or interface-name interpolation: libbpf creates/reuses clsact
  // by ifindex and owns just the filters selected for this instance.
  LibbpfTcOps ops;
  const int attach_err =
      tc_filters_.AttachAll(ifindexes, ingress_fd, egress_fd, ops);
  if (attach_err != 0) {
    std::cerr << "Failed to attach all TC filters: " << strerror(-attach_err)
              << std::endl;
    return false;
  }
  // Publish interface coverage only after every ingress/egress succeeded
  // and the observed name/index set has remained stable during attach.
  std::vector<NetRawSample> final_snapshot;
  std::vector<detail::NetInterfaceSample> final_interfaces;
  if (!topology_.Reset(interfaces) || !ReadProcNetDev(&final_snapshot) ||
      !detail::ResolveNetDevInterfaces(final_snapshot,
                                      detail::ResolveNetworkIfIndex,
                                      &final_interfaces) ||
      !topology_.Observe(final_interfaces)) {
    std::cerr << "TC network interface inventory changed during attach"
              << std::endl;
    return false;
  }
  std::cout << "NetEbpfMonitor: eBPF TC hook loaded successfully" << std::endl;
  return true;
}

bool NetEbpfMonitor::Init() {
  if (loaded_) return true;
  // Retry any prior incomplete cleanup before attempting another attachment.
  if (!CleanupEbpf()) return false;
  loaded_ = InitEbpf();
  if (!loaded_) CleanupEbpf();
  return loaded_;
}

bool NetEbpfMonitor::CleanupEbpf() {
  const bool had_session = skel_ != nullptr || !tc_filters_.Empty();
  loaded_ = false;
  map_fd_ = -1;
  topology_.Clear();
  rate_tracker_.Clear();
  per_cpu_stats_.clear();

  // Neither delete clsact nor flush all ingress/egress filters, including
  // when this process was the one to create clsact. Other managers may use it.
  LibbpfTcOps ops;
  if (!tc_filters_.DetachAll(ops)) {
    LogTcCleanup(tc_filters_.Size(), "unresolved");
    // Keep the skeleton/program IDs alive until we can recheck ownership.
    return false;
  }

  if (skel_) {
    net_stats_bpf__destroy(skel_);
    skel_ = nullptr;
  }
  if (had_session && TcDiagnosticLogEnabled()) {
    LogTcCleanup(0, "clean");
  }
  return true;
}

bool NetEbpfMonitor::ReadAggregatedStats(uint32_t ifindex, NetStats* stats) {
  if (!stats || per_cpu_stats_.empty()) {
    return false;
  }
  // All expected interfaces were seeded before attachment. A missing key
  // is an unavailable source, never a valid all-zero traffic observation.
  if (bpf_map_lookup_elem(map_fd_, &ifindex, per_cpu_stats_.data()) != 0) {
    return false;
  }
  return detail::AggregateNetTrafficCounters(per_cpu_stats_, stats);
}

CollectStatus NetEbpfMonitor::UpdateOnce(
    monitor::proto::MonitorInfo* monitor_info) {
  if (!monitor_info || !loaded_ || map_fd_ < 0 || !topology_.Valid())
    return CollectStatus::kError;

  const auto fail = [this] {
    rate_tracker_.Clear();
    return CollectStatus::kError;
  };

  // Read all interface error/drop counters from one validated procfs
  // traversal. The BPF map is sampled afterwards; these counters are not
  // claimed to be an atomic cross-source kernel snapshot.
  std::vector<NetRawSample> proc_snapshot;
  if (!ReadProcNetDev(&proc_snapshot)) return fail();
  std::vector<detail::NetInterfaceSample> interfaces;
  if (!detail::ResolveNetDevInterfaces(proc_snapshot,
                                       detail::ResolveNetworkIfIndex,
                                       &interfaces) ||
      !topology_.Observe(interfaces)) {
    // Hotplug/reuse can remove the underlying attached filters. Do not
    // resume merely because an ifindex or name reappears in another cycle.
    topology_.Invalidate();
    std::cerr << "TC network interface inventory changed; restart required"
              << std::endl;
    return fail();
  }

  const auto now = std::chrono::steady_clock::now();
  for (auto& row : interfaces) {
    NetStats stats;
    if (!ReadAggregatedStats(row.ifindex, &stats)) return fail();
    // Preserve the error/drop cumulative values from the shared procfs
    // snapshot, replacing only traffic counters with the TC source.
    row.sample.rcv_bytes = stats.rcv_bytes;
    row.sample.rcv_packets = stats.rcv_packets;
    row.sample.snd_bytes = stats.snd_bytes;
    row.sample.snd_packets = stats.snd_packets;
  }
  std::vector<detail::NetRateSample> rates;
  const auto status = rate_tracker_.Update(interfaces, now, &rates);
  if (status == detail::NetRateStatus::kError) return fail();
  if (status == detail::NetRateStatus::kNotReady) return CollectStatus::kNotReady;
  AppendNetworkRates(rates, monitor_info);
  return CollectStatus::kOk;
}

void NetEbpfMonitor::Stop() { CleanupEbpf(); }

}  // namespace monitor
