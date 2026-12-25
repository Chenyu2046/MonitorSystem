#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace monitor::detail {

enum class TcDirection { kIngress, kEgress };

// Legacy TC filter links are not fd-owned. Kernel-selected handle/priority
// plus program ID must be kept to detach precisely this filter.
struct TcFilterRecord {
  std::uint32_t ifindex = 0;
  TcDirection direction = TcDirection::kIngress;
  std::uint32_t handle = 0;
  std::uint32_t priority = 0;
  std::uint32_t program_id = 0;

  bool HasIdentity() const {
    return ifindex != 0 && handle != 0 && priority != 0 && program_id != 0;
  }
};

// Operations are injected to test ownership/rollback without CAP_NET_ADMIN.
// CreateHook installs or reuses clsact; this registry never destroys or flushes
// a shared hook or qdisc. Operations return libbpf-style negative errno.
class TcFilterRegistry {
 public:
  bool Empty() const { return owned_.empty(); }
  std::size_t Size() const { return owned_.size(); }

  template <class Ops>
  int AttachAll(const std::vector<std::uint32_t>& ifindexes,
                int ingress_fd, int egress_fd, Ops& ops) {
    if (!Empty()) return -EBUSY;
    // Reserve before attaching any kernel resource, to avoid allocation
    // failures between a successful attach and ownership registration.
    owned_.reserve(ifindexes.size() * 2);
    for (const auto ifindex : ifindexes) {
      const int hook_err = ops.CreateHook(ifindex);
      if (hook_err != 0 && hook_err != -EEXIST) {
        DetachAll(ops);
        return hook_err;
      }
      for (const auto direction : {TcDirection::kIngress,
                                   TcDirection::kEgress}) {
        TcFilterRecord record{ifindex, direction};
        const int fd = direction == TcDirection::kIngress ? ingress_fd
                                                            : egress_fd;
        const int err = ops.Attach(fd, &record);
        // Record a complete, verified netlink echo even if the adapter
        // subsequently reported an error, so a partially observed attach
        // is also considered for exact rollback.
        if (record.HasIdentity()) owned_.push_back(record);
        if (err != 0 || !record.HasIdentity()) {
          DetachAll(ops);
          return err != 0 ? err : -EIO;
        }
      }
    }
    return 0;
  }

  // Only delete a filter if its exact tuple still refers to our program.
  // If an external manager replaced it or removed the interface, forget
  // ownership without detaching anything. Retry unresolved query/detach
  // failures on subsequent cleanup calls.
  //
  // Legacy bpf_tc_query and bpf_tc_detach are separate operations, not an
  // atomic compare-and-delete. Deploy in a namespace where another manager
  // will not concurrently replace filters between these operations.
  template <class Ops>
  bool DetachAll(Ops& ops) {
    for (std::size_t i = owned_.size(); i > 0; --i) {
      const auto& record = owned_[i - 1];
      std::uint32_t current_id = 0;
      const int query_err = ops.Query(record, &current_id);
      if (query_err != 0 && !IsAbsent(query_err)) {
        continue;
      }
      if (query_err == 0 && current_id == record.program_id) {
        const int detach_err = ops.Detach(record);
        if (detach_err != 0 && !IsAbsent(detach_err)) {
          continue;
        }
      }
      // Missing, foreign, or successfully removed filter is no longer ours.
      owned_.erase(owned_.begin() + (i - 1));
    }
    return Empty();
  }

 private:
  static bool IsAbsent(int error) {
    return error == -ENOENT || error == -ENODEV;
  }
  std::vector<TcFilterRecord> owned_;
};

}  // namespace monitor::detail
