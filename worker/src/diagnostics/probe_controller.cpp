/**
 * @file probe_controller.cpp
 * @brief eBPF/perf Probe 的加载、attach、map 聚合和状态控制实现。
 *
 * 状态机 -> DesiredFor() -> LoadProbe()/Attach -> BPF map ->
 * CollectSnapshot() -> MonitorPusher protobuf。ENABLE_EBPF 未启用时，
 * Controller 保留 unavailable 语义，不改变普通监控路径；attach 失败
 * 按固定次数和递增间隔重试，避免每轮采集反复创建内核对象。
 */

#include "diagnostics/probe_controller.h"
#include "diagnostics/detail/probe_map_traversal.h"
#include "diagnostics/detail/probe_cpu_list.h"
#include "diagnostics/detail/probe_snapshot_math.h"
#include "diagnostics/detail/probe_snapshot_rank.h"
#include "diagnostics/detail/probe_percpu_scratch.h"
#include "diagnostics/detail/probe_map_schema.h"
#include "diagnostics/probe_experiment_log.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

#ifdef ENABLE_EBPF
#include <sys/syscall.h>
#include <unistd.h>

#include <array>
#include <cstring>
#include <fstream>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <linux/perf_event.h>
#endif

namespace monitor::diagnostics {
namespace {

constexpr std::uint32_t kMaxAttachRetries = 3;
constexpr auto kAttachRetryBaseDelay = std::chrono::seconds(5);
constexpr std::array<ProbeKind, 5> kProbeKinds = {
    ProbeKind::kTcp, ProbeKind::kBlockIo, ProbeKind::kScheduler,
    ProbeKind::kOnCpuProfile, ProbeKind::kOffCpuProfile};

/** @brief 判断一个失败 Probe 是否已达到下一次 attach 重试时间。 */
bool AttachRetryDue(const ProbeController::ProbeStatus& status,
                   ProfileSession::Clock::time_point now) {
  return status.retry_count < kMaxAttachRetries &&
         status.next_retry_at != ProfileSession::Clock::time_point::max() &&
         now >= status.next_retry_at;
}

/**
 * @brief 按 5s、10s 等递增间隔安排 attach 重试，最多尝试三次。
 */
void ScheduleAttachRetry(ProbeController::ProbeStatus* status,
                         ProfileSession::Clock::time_point now) {
  if (!status) return;
  ++status->retry_count;
  if (status->retry_count >= kMaxAttachRetries) {
    status->next_retry_at = ProfileSession::Clock::time_point::max();
    return;
  }
  const auto multiplier = 1u << (status->retry_count - 1);
  const auto delay = std::chrono::duration_cast<ProfileSession::Clock::duration>(
      kAttachRetryBaseDelay * static_cast<int>(multiplier));
  const auto latest = ProfileSession::Clock::time_point::max();
  // Saturation is the explicit no-further-retry sentinel. Never overflow
  // the monotonic clock representation or retry immediately after wrapping.
  status->next_retry_at = now >= latest - delay ? latest : now + delay;
}

/** @brief attach 成功或 Probe 被撤销时清空重试状态。 */
void ClearAttachRetry(ProbeController::ProbeStatus* status) {
  if (!status) return;
  status->retry_count = 0;
  status->next_retry_at = ProfileSession::Clock::time_point::min();
}

#ifdef ENABLE_EBPF

struct TcpKey {
  // 以 TGID/PID 区分进程与线程，value 记录该任务的 TCP 重传累计次数。
  std::uint32_t tgid;
  std::uint32_t pid;
};

struct TcpValue {
  std::uint64_t retransmissions;
};

struct BlockValue {
  // block_io_stats_map 的聚合值；latency 单位是纳秒，count 用于求平均。
  std::uint64_t count;
  std::uint64_t read_count;
  std::uint64_t write_count;
  std::uint64_t total_latency_ns;
  std::uint64_t max_latency_ns;
};

struct SchedulerValue {
  // Scheduler Probe 按任务累计上下文切换和唤醒次数。
  std::uint64_t switches;
  std::uint64_t wakeups;
};

struct OnCpuKey {
  // On-CPU map 按任务和 user/kernel stack id 聚合 perf_event 采样次数。
  std::uint32_t tgid;
  std::uint32_t pid;
  std::int32_t user_stack_id;
  std::int32_t kernel_stack_id;
};

struct OnCpuValue {
  std::uint64_t samples;
};

struct OffCpuKey {
  // Off-CPU map 按线程和内核栈聚合阻塞时长。
  std::uint32_t pid;
  std::int32_t kernel_stack_id;
};

struct OffCpuValue {
  std::uint64_t total_duration_ns;
  std::uint64_t samples;
};

struct ObjectDeleter {
  void operator()(bpf_object* object) const noexcept { bpf_object__close(object); }
};

struct LinkDeleter {
  void operator()(bpf_link* link) const noexcept { bpf_link__destroy(link); }
};

using BpfObject = std::unique_ptr<bpf_object, ObjectDeleter>;
using BpfLink = std::unique_ptr<bpf_link, LinkDeleter>;

struct LoadedProbe {
  // Link destruction precedes object destruction, even on exception or a
  // partially successful attach. A successful perf link owns its event fd.
  BpfObject object;
  std::vector<BpfLink> links;
};

// Modern libbpf returns nullptr and sets errno; older releases may return an
// error pointer. Do not store either kind in a resource owner.
int PointerError(const void* pointer) {
  if (!pointer) return errno ? -errno : -EIO;
  return static_cast<int>(libbpf_get_error(pointer));
}

// libbpf versions may return a negative errno directly, or -1 and errno.
int CallError(int rc) {
  if (rc == 0) return 0;
  if (rc == -1 && errno) return -errno;
  return rc < 0 ? rc : -EIO;
}

int LookupMap(int map_fd, const void* key, void* value) {
  errno = 0;
  return CallError(bpf_map_lookup_elem(map_fd, key, value));
}

struct MapDescriptor {
  int fd = -1;
  std::uint32_t max_entries = 0;
};

// The buffers below use a C++ description of the BPF object ABI. Reject stale
// or mismatched user-configured object files before passing any buffer to BPF.
int FindTypedMap(const LoadedProbe& loaded, const char* name,
                 bpf_map_type type, std::size_t key_size,
                 std::size_t value_size, std::uint32_t entry_limit,
                 MapDescriptor* result, bool verify_kernel = false) {
  auto* map = bpf_object__find_map_by_name(loaded.object.get(), name);
  if (!map) return -ENOENT;
  const int fd = bpf_map__fd(map);
  if (fd < 0) return fd;
  const detail::ProbeMapSchema expected{
      static_cast<std::uint32_t>(type), key_size, value_size, entry_limit};
  const detail::ProbeMapSchema metadata{
      static_cast<std::uint32_t>(bpf_map__type(map)), bpf_map__key_size(map),
      bpf_map__value_size(map), bpf_map__max_entries(map)};
  const int abi_error = detail::ValidateProbeMapSchema(expected, metadata);
  if (abi_error) return abi_error;
  if (verify_kernel) {
    bpf_map_info info{};
    std::uint32_t info_size = sizeof(info);
    errno = 0;
    const int info_error = CallError(bpf_obj_get_info_by_fd(fd, &info, &info_size));
    if (info_error) return info_error;
    if (info_size < offsetof(bpf_map_info, max_entries) + sizeof(info.max_entries)) {
      return -EPROTO;
    }
    const detail::ProbeMapSchema kernel{
        info.type, info.key_size, info.value_size, info.max_entries};
    if (!detail::SameProbeMapSchema(metadata, kernel)) return -EPROTO;
  }
  *result = {fd, metadata.max_entries};
  return 0;
}

template <typename Key, typename Value, typename Consume>
int ReadPerCpuHash(const LoadedProbe& loaded, const char* name,
                   std::uint32_t entry_limit, Consume consume) {
  // Per-CPU syscall values are padded to 8 bytes; these ABI structs already
  // meet that stride. A different-sized map is rejected by FindTypedMap.
  static_assert(sizeof(Value) % 8 == 0, "BPF per-CPU value stride");
  MapDescriptor map;
  const int error = FindTypedMap(loaded, name, BPF_MAP_TYPE_LRU_PERCPU_HASH,
                                 sizeof(Key), sizeof(Value), entry_limit, &map);
  if (error) return error;
  const int possible_cpus = libbpf_num_possible_cpus();
  std::vector<Value> per_cpu;
  const int scratch_error = detail::AllocatePerCpuScratch(possible_cpus, &per_cpu);
  if (scratch_error) return scratch_error;
  return detail::TraverseBoundedHash<Key>(
      map.max_entries,
      [&](const Key* cursor, Key* next) {
        errno = 0;
        return CallError(bpf_map_get_next_key(map.fd, cursor, next));
      },
      [&](const Key& key) {
        const int lookup_error = LookupMap(map.fd, &key, per_cpu.data());
        if (lookup_error) return lookup_error;
        return consume(key, per_cpu);
      });
}

/** A negative stack id is a legitimate failed kernel stack capture. Preserve
 * the count with no addresses; a failed lookup of a positive id is different. */
int ReadStackTrace(const MapDescriptor& map, std::int32_t stack_id,
                   std::vector<std::uint64_t>* addresses) {
  if (!addresses || map.fd < 0) return -EINVAL;
  addresses->clear();
  if (!detail::ValidProfileStackId(stack_id, map.max_entries)) return -ERANGE;
  if (stack_id < 0) return 0;

  std::array<std::uint64_t, kMaxProfileStackDepth> values{};
  const int error = LookupMap(map.fd, &stack_id, values.data());
  if (error) return error;
  addresses->reserve(kMaxProfileStackDepth);
  for (const auto address : values) {
    if (address == 0) break;
    addresses->push_back(address);
  }
  return 0;
}

const char* ObjectName(ProbeKind kind) {
  switch (kind) {
    case ProbeKind::kTcp:
      return "tcp_diag.bpf.o";
    case ProbeKind::kBlockIo:
      return "block_io_diag.bpf.o";
    case ProbeKind::kScheduler:
      return "sched_diag.bpf.o";
    case ProbeKind::kOnCpuProfile:
      return "oncpu_profile.bpf.o";
    case ProbeKind::kOffCpuProfile:
      return "offcpu_profile.bpf.o";
  }
  return "";
}

void DestroyLoadedProbe(LoadedProbe* probe) {
  if (!probe) return;
  probe->links.clear();
  probe->object.reset();
}

bool AttachGenericPrograms(bpf_object* object, LoadedProbe* loaded,
                           int* error) {
  bpf_program* program = nullptr;
  bpf_object__for_each_program(program, object) {
    bpf_link* link = bpf_program__attach(program);
    const int attach_error = PointerError(link);
    if (attach_error) {
      if (error) {
        *error = static_cast<int>(attach_error);
      }
      return false;
    }
    BpfLink owned_link(link);
    loaded->links.push_back(std::move(owned_link));
  }
  return !loaded->links.empty();
}

int ReadOnlineCpuIds(std::size_t max_cpus, std::vector<int>* cpus) {
  errno = 0;
  std::ifstream stream("/sys/devices/system/cpu/online");
  if (!stream) return errno ? -errno : -EIO;
  std::string list;
  if (!std::getline(stream, list)) return -EIO;
  return detail::ParseOnlineCpuList(list, max_cpus, cpus);
}

bool AttachOnCpuProgram(bpf_object* object, int sample_hz, LoadedProbe* loaded,
                        int* error) {
  bpf_program* program = nullptr;
  bpf_object__for_each_program(program, object) { break; }
  if (!program) {
    if (error) {
      *error = -EINVAL;
    }
    return false;
  }

  const int possible_cpus = libbpf_num_possible_cpus();
  const int cpu_count_error = detail::ValidatePerCpuScratch(possible_cpus, 8);
  if (cpu_count_error) {
    if (error) *error = cpu_count_error;
    return false;
  }
  std::vector<int> online_cpus;
  const auto max_cpus = static_cast<std::size_t>(possible_cpus);
  const int cpus_error = ReadOnlineCpuIds(max_cpus, &online_cpus);
  if (cpus_error) {
    if (error) *error = cpus_error;
    return false;
  }

  perf_event_attr attr{};
  attr.size = sizeof(attr);
  attr.type = PERF_TYPE_SOFTWARE;
  attr.config = PERF_COUNT_SW_CPU_CLOCK;
  attr.freq = 1;
  attr.sample_freq = static_cast<std::uint64_t>(sample_hz);
  attr.disabled = 1;
  attr.exclude_hv = 1;

  for (int cpu : online_cpus) {
    const int fd =
        static_cast<int>(syscall(SYS_perf_event_open, &attr, -1, cpu, -1,
                                 PERF_FLAG_FD_CLOEXEC));
    if (fd < 0) {
      if (error) {
        *error = -errno;
      }
      return false;
    }

    bpf_link* link = bpf_program__attach_perf_event(program, fd);
    const int attach_error = PointerError(link);
    if (attach_error) {
      const int saved_error = attach_error;
      close(fd);  // ownership was not transferred on a failed attach.
      if (error) *error = saved_error ? saved_error : -EIO;
      return false;
    }
    // libbpf attaches and enables the event and transfers its fd to link.
    // https://github.com/torvalds/linux/blob/master/samples/bpf/trace_event_user.c
    BpfLink owned_link(link);
    loaded->links.push_back(std::move(owned_link));
  }

  // Hotplug during setup may leave a silently incomplete profiling set.
  // Refuse the whole staged attachment, and let the controller retry, if
  // the online CPU list changed before we completed attach. CPU coverage
  // is the stable list observed during setup, not a hotplug subscription.
  std::vector<int> verified;
  const int verified_error = ReadOnlineCpuIds(max_cpus, &verified);
  if (verified_error || verified != online_cpus) {
    if (error) *error = verified_error ? verified_error : -EAGAIN;
    return false;
  }
  return true;
}

int ValidateProbeMaps(const LoadedProbe& loaded, ProbeKind kind) {
  MapDescriptor map;
  const auto hash = [&](const char* name, std::size_t key, std::size_t value,
                        std::uint32_t entry_limit) {
    return FindTypedMap(loaded, name, BPF_MAP_TYPE_LRU_PERCPU_HASH,
                        key, value, entry_limit, &map, true);
  };
  const auto stack = [&](const char* name) {
    return FindTypedMap(loaded, name, BPF_MAP_TYPE_STACK_TRACE,
                        sizeof(std::uint32_t),
                        sizeof(std::uint64_t) * kMaxProfileStackDepth,
                        16384, &map, true);
  };
  switch (kind) {
    case ProbeKind::kTcp:
      return hash("tcp_diag_map", sizeof(TcpKey), sizeof(TcpValue), 1024);
    case ProbeKind::kBlockIo:
      return FindTypedMap(loaded, "block_io_stats_map", BPF_MAP_TYPE_PERCPU_ARRAY,
                          sizeof(std::uint32_t), sizeof(BlockValue), 1, &map, true);
    case ProbeKind::kScheduler:
      return hash("sched_stats_map", sizeof(std::uint32_t),
                  sizeof(SchedulerValue), 4096);
    case ProbeKind::kOnCpuProfile: {
      const int error = stack("oncpu_stack_traces");
      return error ? error : hash("oncpu_stack_counts", sizeof(OnCpuKey),
                                  sizeof(OnCpuValue), 4096);
    }
    case ProbeKind::kOffCpuProfile: {
      const int error = stack("offcpu_stack_traces");
      return error ? error : hash("offcpu_aggregate", sizeof(OffCpuKey),
                                  sizeof(OffCpuValue), 8192);
    }
  }
  return -EINVAL;
}

bool LoadProbe(const std::string& object_dir, ProbeKind kind, int sample_hz,
               LoadedProbe* loaded, int* error) {
  const std::string path = object_dir + "/" + ObjectName(kind);
  bpf_object* raw_object = bpf_object__open_file(path.c_str(), nullptr);
  const int open_error = PointerError(raw_object);
  if (open_error) {
    if (error) *error = open_error;
    return false;
  }

  LoadedProbe staged;
  staged.object.reset(raw_object);
  errno = 0;
  const int load_error = CallError(bpf_object__load(staged.object.get()));
  if (load_error) {
    if (error) *error = load_error;
    return false;
  }

  // Never advertise an attached/ready diagnostic object whose expected
  // maps cannot produce ABI-compatible snapshots. Check kernel map info
  // only during setup to keep routine sampling off the extra syscall path.
  const int schema_error = ValidateProbeMaps(staged, kind);
  if (schema_error) {
    if (error) *error = schema_error;
    return false;
  }

  const bool attached =
      kind == ProbeKind::kOnCpuProfile
          ? AttachOnCpuProgram(staged.object.get(), sample_hz, &staged, error)
          : AttachGenericPrograms(staged.object.get(), &staged, error);
  if (!attached) {
    if (error && *error == 0) *error = -EINVAL;
    return false;
  }

  // Publish only the complete collection of resources.
  DestroyLoadedProbe(loaded);
  loaded->object = std::move(staged.object);
  loaded->links = std::move(staged.links);
  return true;
}

int ReadTcpMap(const LoadedProbe& loaded, DiagnosticSnapshot* snapshot) {
  return ReadPerCpuHash<TcpKey, TcpValue>(
      loaded, "tcp_diag_map", 1024,
      [&](const TcpKey& key, const std::vector<TcpValue>& per_cpu) {
        std::uint64_t retransmissions = 0;
        for (const auto& value : per_cpu) {
          if (!detail::CheckedCounterAdd(value.retransmissions, &retransmissions)) {
            return -EOVERFLOW;
          }
        }
        snapshot->tcp.push_back({key.tgid, key.pid, retransmissions});
        return 0;
      });
}

int ReadBlockMap(const LoadedProbe& loaded, DiagnosticSnapshot* snapshot) {
  static_assert(sizeof(BlockValue) % 8 == 0, "BPF per-CPU value stride");
  MapDescriptor map;
  const int map_error = FindTypedMap(
      loaded, "block_io_stats_map", BPF_MAP_TYPE_PERCPU_ARRAY,
      sizeof(std::uint32_t), sizeof(BlockValue), 1, &map);
  if (map_error) return map_error;
  const int possible_cpus = libbpf_num_possible_cpus();
  std::vector<BlockValue> per_cpu;
  const int scratch_error = detail::AllocatePerCpuScratch(possible_cpus, &per_cpu);
  if (scratch_error) return scratch_error;
  std::uint32_t zero = 0;
  const int error = LookupMap(map.fd, &zero, per_cpu.data());
  if (error) return error;

  BlockIoDiagnosticSample sample;
  for (const auto& value : per_cpu) {
    if (!detail::PlausibleBlockCounters(value.count, value.read_count,
                                        value.write_count,
                                        value.total_latency_ns,
                                        value.max_latency_ns)) {
      return -EAGAIN;  // concurrent copy may have observed a torn tuple
    }
    if (!detail::CheckedCounterAdd(value.count, &sample.count) ||
        !detail::CheckedCounterAdd(value.read_count, &sample.read_count) ||
        !detail::CheckedCounterAdd(value.write_count, &sample.write_count) ||
        !detail::CheckedCounterAdd(value.total_latency_ns, &sample.total_latency_ns)) {
      return -EOVERFLOW;
    }
    if (value.max_latency_ns > sample.max_latency_ns) {
      sample.max_latency_ns = value.max_latency_ns;
    }
  }
  if (!detail::PlausibleBlockCounters(sample.count, sample.read_count,
                                      sample.write_count,
                                      sample.total_latency_ns,
                                      sample.max_latency_ns)) {
    return -EAGAIN;
  }
  snapshot->block_io.push_back(sample);
  return 0;
}

int ReadSchedulerMap(const LoadedProbe& loaded, DiagnosticSnapshot* snapshot) {
  const int error = ReadPerCpuHash<std::uint32_t, SchedulerValue>(
      loaded, "sched_stats_map", 4096,
      [&](std::uint32_t key, const std::vector<SchedulerValue>& per_cpu) {
        SchedulerDiagnosticSample sample;
        sample.pid = key;
        for (const auto& value : per_cpu) {
          if (!detail::CheckedCounterAdd(value.switches, &sample.switches) ||
              !detail::CheckedCounterAdd(value.wakeups, &sample.wakeups)) {
            return -EOVERFLOW;
          }
        }
        snapshot->scheduler.push_back(sample);
        return 0;
      });
  if (error) return error;
  detail::KeepTopDiagnostics(&snapshot->scheduler,
                             detail::SchedulerRanksBefore);
  return 0;
}

int FindStackMap(const LoadedProbe& loaded, const char* name,
                 MapDescriptor* result) {
  return FindTypedMap(loaded, name, BPF_MAP_TYPE_STACK_TRACE,
                      sizeof(std::uint32_t),
                      sizeof(std::uint64_t) * kMaxProfileStackDepth,
                      16384, result);
}

int ReadOnCpuMap(const LoadedProbe& loaded, DiagnosticSnapshot* snapshot) {
  MapDescriptor stack_map;
  const int error = FindStackMap(loaded, "oncpu_stack_traces", &stack_map);
  if (error) return error;
  auto& records = snapshot->profiling.on_cpu;
  const int aggregate_error = ReadPerCpuHash<OnCpuKey, OnCpuValue>(
      loaded, "oncpu_stack_counts", 4096,
      [&](const OnCpuKey& key, const std::vector<OnCpuValue>& per_cpu) {
        OnCpuProfileSample sample;
        sample.tgid = key.tgid;
        sample.pid = key.pid;
        sample.user_stack_id = key.user_stack_id;
        sample.kernel_stack_id = key.kernel_stack_id;
        if (!detail::ValidProfileStackId(sample.user_stack_id, stack_map.max_entries) ||
            !detail::ValidProfileStackId(sample.kernel_stack_id, stack_map.max_entries)) {
          return -ERANGE;
        }
        for (const auto& value : per_cpu) {
          if (!detail::CheckedCounterAdd(value.samples, &sample.samples)) {
            return -EOVERFLOW;
          }
        }
        if (sample.samples == 0) return 0;  // insertion may be in progress
        records.push_back(std::move(sample));
        return 0;
      });
  if (aggregate_error) return aggregate_error;
  return detail::MaterializeProfileTop(
      &records, detail::OnCpuRanksBefore, [&](OnCpuProfileSample& sample) {
        const int user_error = ReadStackTrace(
            stack_map, sample.user_stack_id, &sample.user_stack);
        if (user_error) return user_error;
        return ReadStackTrace(
            stack_map, sample.kernel_stack_id, &sample.kernel_stack);
      });
}

int ReadOffCpuMap(const LoadedProbe& loaded, DiagnosticSnapshot* snapshot) {
  MapDescriptor stack_map;
  const int error = FindStackMap(loaded, "offcpu_stack_traces", &stack_map);
  if (error) return error;
  auto& records = snapshot->profiling.off_cpu;
  const int aggregate_error = ReadPerCpuHash<OffCpuKey, OffCpuValue>(
      loaded, "offcpu_aggregate", 8192,
      [&](const OffCpuKey& key, const std::vector<OffCpuValue>& per_cpu) {
        OffCpuProfileSample sample;
        sample.pid = key.pid;
        sample.kernel_stack_id = key.kernel_stack_id;
        if (!detail::ValidProfileStackId(sample.kernel_stack_id, stack_map.max_entries)) {
          return -ERANGE;
        }
        for (const auto& value : per_cpu) {
          if (!detail::CheckedCounterAdd(value.total_duration_ns,
                                         &sample.total_duration_ns) ||
              !detail::CheckedCounterAdd(value.samples, &sample.samples)) {
            return -EOVERFLOW;
          }
        }
        if (sample.samples == 0) {
          return sample.total_duration_ns == 0 ? 0 : -EAGAIN;
        }
        records.push_back(std::move(sample));
        return 0;
      });
  if (aggregate_error) return aggregate_error;
  return detail::MaterializeProfileTop(
      &records, detail::OffCpuRanksBefore,
      [&](OffCpuProfileSample& sample) {
        return ReadStackTrace(stack_map, sample.kernel_stack_id,
                              &sample.kernel_stack);
      });
}

#endif  // ENABLE_EBPF

class NativeBackend final : public ProbeController::Backend {
 public:
  bool CanAttach() const noexcept override {
#ifdef ENABLE_EBPF
    return true;
#else
    return false;
#endif
  }

  int Attach(ProbeKind kind, const std::string& object_dir,
             int sample_hz) override {
#ifdef ENABLE_EBPF
    int error = 0;
    if (LoadProbe(object_dir, kind, sample_hz, &probes_[Position(kind)],
                  &error)) {
      return 0;
    }
    return error ? error : -EIO;
#else
    (void)kind;
    (void)object_dir;
    (void)sample_hz;
    return -ENOTSUP;
#endif
  }

  void Detach(ProbeKind kind) noexcept override {
#ifdef ENABLE_EBPF
    DestroyLoadedProbe(&probes_[Position(kind)]);
#else
    (void)kind;
#endif
  }

  int Read(ProbeKind kind, DiagnosticSnapshot* snapshot) override {
#ifdef ENABLE_EBPF
    const auto& loaded = probes_[Position(kind)];
    if (!loaded.object) return -ENODEV;
    switch (kind) {
      case ProbeKind::kTcp:
        return ReadTcpMap(loaded, snapshot);
      case ProbeKind::kBlockIo:
        return ReadBlockMap(loaded, snapshot);
      case ProbeKind::kScheduler:
        return ReadSchedulerMap(loaded, snapshot);
      case ProbeKind::kOnCpuProfile:
        return ReadOnCpuMap(loaded, snapshot);
      case ProbeKind::kOffCpuProfile:
        return ReadOffCpuMap(loaded, snapshot);
    }
    return -EINVAL;
#else
    (void)kind;
    (void)snapshot;
    return -ENOTSUP;
#endif
  }

 private:
#ifdef ENABLE_EBPF
  static std::size_t Position(ProbeKind kind) {
    return static_cast<std::size_t>(kind);
  }
  std::array<LoadedProbe, kProbeKinds.size()> probes_;
#endif
};

}  // namespace

ProbeController::ProbeController(std::string object_dir, int profile_sample_hz,
                                 int profile_max_duration_sec,
                                 DiagnosticProbeMode mode,
                                 bool stack_profiling_enabled,
                                 bool lifecycle_log,
                                 std::unique_ptr<Backend> backend)
    : object_dir_(object_dir.empty() ? "worker/src/ebpf/.output"
                                     : std::move(object_dir)),
      profile_sample_hz_(std::max(1, profile_sample_hz)),
      profile_max_duration_(
          std::chrono::seconds(std::max(1, profile_max_duration_sec))),
      mode_(mode),
      stack_profiling_enabled_(stack_profiling_enabled),
      lifecycle_log_(lifecycle_log),
      backend_(backend ? std::move(backend)
                       : std::make_unique<NativeBackend>()) {}

ProbeController::~ProbeController() { Reset(); }

void ProbeController::Reset() {
  if (profile_session_) {
    profile_session_->Close();
    profile_session_.reset();
  }
  for (auto kind : kProbeKinds) Release(kind);
  desired_probes_.clear();
  initialized_ = false;
  profile_expired_ = false;
}

bool ProbeController::Apply(ObservabilityState state, ProfileType profile_type,
                            ProfileSession::Clock::time_point now) {
  // Apply 是状态机与内核 Probe 之间的唯一编排点：先处理 profiling
  // session 生命周期，再根据目标集合增量 attach/detach，最后更新重试
  // 状态。调用发生在 MonitorPusher 的控制循环中。
  const bool profiling_requested =
      stack_profiling_enabled_ && state == ObservabilityState::kProfiling;
  if (!profiling_requested) {
    profile_expired_ = false;
  }
  const bool profile_expired =
      profile_session_ && profiling_requested && profile_session_->Expired(now);
  if (profile_session_ &&
      (!profiling_requested || profile_session_->type() != profile_type ||
       profile_expired)) {
    profile_session_->Close();
    profile_session_.reset();
  }

  if (profile_expired) {
    profile_expired_ = true;
  }
  if (profiling_requested && !profile_session_ && !profile_expired_) {
    profile_session_ = std::make_unique<ProfileSession>(
        next_profile_id_++, profile_type, profile_max_duration_, std::nullopt,
        [this] { DetachProfile(); });
    profile_session_->Start(now);
  }

  const bool profile_active =
      profile_session_ && profile_session_->active() && profiling_requested;
  // desired 只描述当前状态所需的 Probe；例如 SUSPECT 只需要 TCP/Block
  // I/O，DIAGNOSTIC 再增加 Scheduler，profiling 才增加一种 stack Probe。
  const auto desired = DesiredFor(state, profile_type, profile_active, mode_);
  const bool changed = !initialized_ || desired != desired_probes_;

  const auto all_available_now = [this] {
    for (const ProbeKind kind : desired_probes_) {
      const ProbeStatus& status = statuses_[Index(kind)];
      if (!status.requested || !status.available || !status.attached) {
        return false;
      }
    }
    return true;
  };

  if (!changed) {
    bool retry_due = false;
    if (backend_->CanAttach()) {
      for (const ProbeKind kind : desired_probes_) {
        const ProbeStatus& status = statuses_[Index(kind)];
        if (!status.attached && AttachRetryDue(status, now)) {
          retry_due = true;
          break;
        }
      }
    }
    if (!retry_due) return all_available_now();
  }

  // Reconcile each specific probe rather than rebuilding on a set change.
  // A still-required live link retains its accumulated map and failures
  // preserve their own retry budget and deadline.
  bool all_available = true;
  for (ProbeKind kind : kProbeKinds) {
    ProbeStatus& status = statuses_[Index(kind)];
    const bool requested = desired.find(kind) != desired.end();
    const bool was_requested = status.requested;
    if (!requested) {
      Release(kind);
      continue;
    }
    status.requested = true;
    if (status.attached) {
      all_available = all_available && status.available;
      continue;
    }

    if (!backend_->CanAttach()) {
      status.last_error = -ENOTSUP;
      status.snapshot_ok = false;
      status.snapshot_error = -ENOTSUP;
      if (!was_requested) {
        LogLifecycle(kind, "attach_unavailable", status.last_error);
      }
      all_available = false;
      continue;
    }
    if (was_requested && !AttachRetryDue(status, now)) {
      all_available = false;
      continue;
    }

    status.last_error = backend_->Attach(kind, object_dir_, profile_sample_hz_);
    status.attached = status.last_error == 0;
    status.available = status.attached;
    // Old snapshot status does not describe a newly opened map.
    status.snapshot_ok = false;
    status.snapshot_error = status.last_error;
    LogLifecycle(kind, status.attached ? "attached" : "attach_failed",
                 status.last_error);
    if (status.attached) {
      ClearAttachRetry(&status);
    } else {
      ScheduleAttachRetry(&status, now);
    }
    all_available = all_available && status.available;
  }

  desired_probes_ = desired;
  initialized_ = true;
  ++apply_count_;
  return all_available;
}

bool ProbeController::CollectSnapshot(DiagnosticSnapshot* snapshot) {
  if (!snapshot) return false;
  *snapshot = {};

  // Availability describes attachment. A separate per-probe status describes
  // whether the most recent read was successful, including empty maps.
  snapshot->tcp_available = Status(ProbeKind::kTcp).attached;
  snapshot->block_io_available = Status(ProbeKind::kBlockIo).attached;
  snapshot->scheduler_available = Status(ProbeKind::kScheduler).attached;
  snapshot->profiling.on_cpu_available =
      Status(ProbeKind::kOnCpuProfile).attached;
  snapshot->profiling.off_cpu_available =
      Status(ProbeKind::kOffCpuProfile).attached;

  bool success = true;
  for (const auto kind : kProbeKinds) {
    auto& status = MutableStatus(kind);
    if (!status.attached) {
      status.snapshot_ok = !status.requested;
      status.snapshot_error = status.snapshot_ok ? 0 : status.last_error;
      success = status.snapshot_ok && success;
      continue;
    }

    // A map may fail after returning some keys. Stage one probe at a time,
    // then publish only complete per-probe results.
    DiagnosticSnapshot staged;
    status.snapshot_error = backend_->Read(kind, &staged);
    status.snapshot_ok = status.snapshot_error == 0;
    if (!status.snapshot_ok) {
      success = false;
      continue;
    }
    switch (kind) {
      case ProbeKind::kTcp:
        snapshot->tcp = std::move(staged.tcp);
        break;
      case ProbeKind::kBlockIo:
        snapshot->block_io = std::move(staged.block_io);
        break;
      case ProbeKind::kScheduler:
        snapshot->scheduler = std::move(staged.scheduler);
        break;
      case ProbeKind::kOnCpuProfile:
        snapshot->profiling.on_cpu = std::move(staged.profiling.on_cpu);
        break;
      case ProbeKind::kOffCpuProfile:
        snapshot->profiling.off_cpu = std::move(staged.profiling.off_cpu);
        break;
    }
  }
  return success;
}

const ProbeController::ProbeStatus& ProbeController::Status(
    ProbeKind kind) const {
  return statuses_[Index(kind)];
}

ProbeController::ProbeStatus& ProbeController::MutableStatus(ProbeKind kind) {
  return statuses_[Index(kind)];
}

std::size_t ProbeController::Index(ProbeKind kind) {
  switch (kind) {
    case ProbeKind::kTcp:
      return 0;
    case ProbeKind::kBlockIo:
      return 1;
    case ProbeKind::kScheduler:
      return 2;
    case ProbeKind::kOnCpuProfile:
      return 3;
    case ProbeKind::kOffCpuProfile:
      return 4;
  }
  throw std::out_of_range("invalid probe kind");
}

std::set<ProbeKind> ProbeController::DesiredFor(ObservabilityState state,
                                                ProfileType profile_type,
                                                bool profile_active,
                                                DiagnosticProbeMode mode) {
  // 状态到 Probe 的映射体现诊断成本分层：普通/怀疑/诊断逐级增加资源，
  // profiling 只在 ProfileSession 已 active 时 attach OnCPU 或 OffCPU。
  const auto diagnostics = [] {
    return std::set<ProbeKind>{ProbeKind::kTcp, ProbeKind::kBlockIo,
                              ProbeKind::kScheduler};
  };
  const bool always_on = mode == DiagnosticProbeMode::kAlwaysOn;
  switch (state) {
    case ObservabilityState::kNormal:
      return always_on ? diagnostics() : std::set<ProbeKind>{};
    case ObservabilityState::kSuspect:
      return always_on
                 ? diagnostics()
                 : std::set<ProbeKind>{ProbeKind::kTcp, ProbeKind::kBlockIo};
    case ObservabilityState::kDiagnostic:
    case ObservabilityState::kCooldown:
      return diagnostics();
    case ObservabilityState::kProfiling: {
      auto desired = diagnostics();
      if (profile_active) {
        desired.insert(profile_type == ProfileType::kOnCpu
                           ? ProbeKind::kOnCpuProfile
                           : ProbeKind::kOffCpuProfile);
      }
      return desired;
    }
  }
  return {};
}

void ProbeController::Release(ProbeKind kind) {
  auto& status = MutableStatus(kind);
  if (status.attached) {
    backend_->Detach(kind);
    LogLifecycle(kind, "detached");
  }
  status = {};
}

void ProbeController::DetachProfile() {
  Release(ProbeKind::kOnCpuProfile);
  Release(ProbeKind::kOffCpuProfile);
}

void ProbeController::LogLifecycle(ProbeKind kind, std::string_view event,
                                   int error) const noexcept {
  if (!lifecycle_log_) return;
  try {
    static constexpr const char* kProbeNames[] = {
        "TCP", "BLOCK_IO", "SCHEDULER", "ONCPU", "OFFCPU"};
    const auto timestamp_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const auto monotonic_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            ProfileSession::Clock::now().time_since_epoch()).count();
    std::ostringstream out;
    out << "[KernScopeProbe] timestamp_ms=" << timestamp_ms
        << " mode="
        << (mode_ == DiagnosticProbeMode::kAlwaysOn ? "always-on" : "adaptive")
        << " probe=" << kProbeNames[Index(kind)] << " event=" << event
        << " error=" << error << " monotonic_ns=" << monotonic_ns;
    WriteProbeExperimentRecord(out.str());
  } catch (...) {
    // Experiment logging is optional. If its output fails after a successful
    // native transition, do not interrupt cleanup or falsify resource state.
    // An incomplete lifecycle log is not valid experiment evidence.
  }
}

}  // namespace monitor::diagnostics
