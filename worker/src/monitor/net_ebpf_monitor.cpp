/**
 * @file net_ebpf_monitor.cpp
 * @brief 实现 TC/eBPF 网卡流量采集、Per-CPU 汇总和速率计算。
 *
 * 初始化阶段为每个非 loopback 网卡挂载 TC ingress/egress 程序；采集阶段
 * 读取累计计数、与上次快照做差，再按实际时间间隔换算成协议需要的速率。
 */

#include "monitor/net_ebpf_monitor.h"

#include <dirent.h>
#include <errno.h>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>
#include <cstdlib>
#include <utility>
#include <algorithm>
#include <fstream>
#include <iostream>
#include <sstream>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/pkt_sched.h>
#include <linux/rtnetlink.h>

#include "monitor_info.pb.h"
#include "monitor/net_monitor.h"

// 包含生成的 skeleton 头文件
#include "monitor/net_stats.skel.h"

namespace monitor {

// 枚举 /sys/class/net，得到当前系统可见网卡的 ifindex。
static std::vector<uint32_t> GetAllIfIndexes() {
  std::vector<uint32_t> indexes;
  DIR* dir = opendir("/sys/class/net");
  if (!dir) return indexes;

  struct dirent* entry;
  while ((entry = readdir(dir)) != nullptr) {
    if (entry->d_name[0] == '.') continue;
    if (strcmp(entry->d_name, "lo") == 0) continue;

    unsigned int ifindex = if_nametoindex(entry->d_name);
    if (ifindex > 0) {
      indexes.push_back(ifindex);
    }
  }
  closedir(dir);
  return indexes;
}

namespace {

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

NetEbpfMonitor::NetEbpfMonitor() {
  last_update_ = std::chrono::steady_clock::now();
}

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

  if (bpf_map__max_entries(skel_->maps.net_stats_map) < 64) {
    return false;
  }

  auto ifindexes = GetAllIfIndexes();
  if (ifindexes.size() > 64 || ifindexes.empty()) {
    return false;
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
  // Publish interface coverage only after every ingress/egress succeeded.
  interface_set_ = std::move(ifindexes);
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
  interface_set_.clear();
  cache_.clear();
  ifname_cache_.clear();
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

static bool ReadErrorCounters(const std::string& ifname, uint64_t* err_in,
                              uint64_t* err_out, uint64_t* drop_in,
                              uint64_t* drop_out) {
  std::ifstream file("/proc/net/dev");
  if (!file.is_open()) return false;
  std::string line;
  if (!std::getline(file, line) || !std::getline(file, line)) return false;

  while (std::getline(file, line)) {
    if (line.find_first_not_of(" \t\r\n") == std::string::npos) continue;
    NetRawSample sample;
    if (!ParseNetDevLine(line, &sample)) return false;
    if (sample.name != ifname) continue;
    *err_in = sample.err_in;
    *err_out = sample.err_out;
    *drop_in = sample.drop_in;
    *drop_out = sample.drop_out;
    return true;
  }
  return false;
}

std::string NetEbpfMonitor::GetIfName(uint32_t ifindex) {
  // 先查缓存
  auto it = ifname_cache_.find(ifindex);
  if (it != ifname_cache_.end()) {
    return it->second;
  }

  // 使用 if_indextoname 获取网卡名
  char ifname[IF_NAMESIZE];
  if (if_indextoname(ifindex, ifname) != nullptr) {
    std::string name(ifname);
    ifname_cache_[ifindex] = name;
    return name;
  }

  return "";
}

bool NetEbpfMonitor::ReadAggregatedStats(uint32_t ifindex, NetStats* stats) {
  if (!stats || per_cpu_stats_.empty()) {
    return false;
  }
  if (bpf_map_lookup_elem(map_fd_, &ifindex, per_cpu_stats_.data()) != 0) {
    if (errno == ENOENT) {
      *stats = {};
      return true;
    }
    return false;
  }

  // Per-CPU map 每个槽位对应一个 CPU，需要在用户态相加后再计算速率。
  *stats = {};
  for (const auto& cpu_stats : per_cpu_stats_) {
    stats->rcv_bytes += cpu_stats.rcv_bytes;
    stats->rcv_packets += cpu_stats.rcv_packets;
    stats->snd_bytes += cpu_stats.snd_bytes;
    stats->snd_packets += cpu_stats.snd_packets;
  }
  return true;
}

CollectStatus NetEbpfMonitor::UpdateOnce(
    monitor::proto::MonitorInfo* monitor_info) {
  if (!monitor_info || !loaded_ || map_fd_ < 0) return CollectStatus::kError;
  auto current_interfaces = GetAllIfIndexes();
  std::sort(current_interfaces.begin(), current_interfaces.end());
  auto expected_interfaces = interface_set_;
  std::sort(expected_interfaces.begin(), expected_interfaces.end());
  if (current_interfaces != expected_interfaces) return CollectStatus::kError;

  const auto now = std::chrono::steady_clock::now();
  struct InterfaceStats {
    uint32_t ifindex;
    NetStats stats;
    NetStatCache previous{};
    bool has_previous = false;
    uint64_t err_in = 0;
    uint64_t err_out = 0;
    uint64_t drop_in = 0;
    uint64_t drop_out = 0;
  };
  std::vector<InterfaceStats> current;
  bool not_ready = false;
  for (const uint32_t ifindex : interface_set_) {
    InterfaceStats value;
    value.ifindex = ifindex;
    if (!ReadAggregatedStats(ifindex, &value.stats)) return CollectStatus::kError;
    const std::string ifname = GetIfName(ifindex);
    if (ifname.empty() || !ReadErrorCounters(ifname, &value.err_in,
                                              &value.err_out, &value.drop_in,
                                              &value.drop_out)) {
      return CollectStatus::kError;
    }
    const auto it = cache_.find(ifindex);
    if (it == cache_.end()) {
      not_ready = true;
    } else {
      const auto& previous = it->second;
      value.previous = previous;
      value.has_previous = true;
      if (value.stats.rcv_bytes < previous.rcv_bytes ||
          value.stats.rcv_packets < previous.rcv_packets ||
          value.stats.snd_bytes < previous.snd_bytes ||
          value.stats.snd_packets < previous.snd_packets ||
          std::chrono::duration<double>(now - previous.timestamp).count() <=
              0) {
        not_ready = true;
      }
    }
    current.push_back(value);
  }

  for (const auto& value : current) {
    cache_[value.ifindex] = {value.stats.rcv_bytes, value.stats.rcv_packets,
                             value.stats.snd_bytes, value.stats.snd_packets,
                             now};
  }
  if (not_ready) return CollectStatus::kNotReady;

  for (const auto& value : current) {
    if (!value.has_previous) return CollectStatus::kNotReady;
    const auto& previous = value.previous;
    const double seconds = std::chrono::duration<double>(
                               now - previous.timestamp)
                               .count();
    auto* net = monitor_info->add_net_info();
    net->set_name(GetIfName(value.ifindex));
    net->set_rcv_rate((value.stats.rcv_bytes - previous.rcv_bytes) /
                      1024.0 / seconds);
    net->set_send_rate((value.stats.snd_bytes - previous.snd_bytes) /
                       1024.0 / seconds);
    net->set_rcv_packets_rate(
        (value.stats.rcv_packets - previous.rcv_packets) / seconds);
    net->set_send_packets_rate(
        (value.stats.snd_packets - previous.snd_packets) / seconds);
    net->set_err_in(value.err_in);
    net->set_err_out(value.err_out);
    net->set_drop_in(value.drop_in);
    net->set_drop_out(value.drop_out);
    net->set_sample_valid(true);
  }
  return CollectStatus::kOk;
}

void NetEbpfMonitor::Stop() { CleanupEbpf(); }

}  // namespace monitor
