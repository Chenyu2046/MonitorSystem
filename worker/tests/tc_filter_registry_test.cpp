// Deterministic ownership and rollback contract; no kernel networking changes.
#include <cstdlib>
#include <iostream>
#include <map>
#include <set>
#include <tuple>

#include "monitor/detail/tc_filter_registry.h"

namespace {
using monitor::detail::TcDirection;
using monitor::detail::TcFilterRecord;
using monitor::detail::TcFilterRegistry;
using Key = std::tuple<std::uint32_t, TcDirection, std::uint32_t, std::uint32_t>;

void Check(bool ok, const char* message) {
  if (!ok) {
    std::cerr << message << '\n';
    std::exit(1);
  }
}

Key Of(const TcFilterRecord& record) {
  return {record.ifindex, record.direction, record.handle, record.priority};
}

struct FakeOps {
  std::set<std::uint32_t> hooks;
  std::map<Key, std::uint32_t> filters;
  std::vector<TcFilterRecord> attached;
  std::vector<TcFilterRecord> detached;
  int attach_calls = 0;
  int fail_attach_at = -1;
  bool echo_on_attach_failure = false;
  std::uint32_t fail_hook_ifindex = 0;
  bool fail_query = false;
  bool fail_detach = false;

  int CreateHook(std::uint32_t ifindex) {
    if (ifindex == fail_hook_ifindex) return -EPERM;
    return hooks.insert(ifindex).second ? 0 : -EEXIST;
  }
  int Attach(int fd, TcFilterRecord* record) {
    ++attach_calls;
    const bool fail = attach_calls == fail_attach_at;
    if (fail && !echo_on_attach_failure) return -EPERM;
    record->handle = static_cast<std::uint32_t>(attach_calls + 20);
    record->priority = 100;
    record->program_id = static_cast<std::uint32_t>(fd + 300);
    Check(filters.emplace(Of(*record), record->program_id).second,
          "test backend must not replace filters");
    attached.push_back(*record);
    return fail ? -EIO : 0;
  }
  int Query(const TcFilterRecord& record, std::uint32_t* id) {
    if (fail_query) return -EIO;
    if (!hooks.count(record.ifindex)) return -ENODEV;
    const auto it = filters.find(Of(record));
    if (it == filters.end()) return -ENOENT;
    *id = it->second;
    return 0;
  }
  int Detach(const TcFilterRecord& record) {
    if (fail_detach) return -EPERM;
    const auto it = filters.find(Of(record));
    Check(it != filters.end() && it->second == record.program_id,
          "detach must address only the exact owned filter");
    filters.erase(it);
    detached.push_back(record);
    return 0;
  }
};

void TestExactCleanupDoesNotFlushForeignFilters() {
  FakeOps ops;
  const Key external{4, TcDirection::kIngress, 11, 100};
  ops.hooks.insert(4);
  ops.filters.emplace(external, 999);
  TcFilterRegistry owner;
  Check(owner.AttachAll({4, 5}, 101, 102, ops) == 0 && owner.Size() == 4,
        "two directions must attach per interface, even on existing clsact");
  Check(owner.DetachAll(ops) && owner.Empty(),
        "all owned filters must be detached");
  Check(ops.filters.size() == 1 && ops.filters.count(external) == 1 &&
            ops.hooks.size() == 2,
        "preexisting filters and all shared qdiscs must remain");
  Check(ops.detached.size() == 4 &&
            Of(ops.detached[0]) == Of(ops.attached[3]) &&
            Of(ops.detached[3]) == Of(ops.attached[0]),
        "owned filters rollback in reverse attach order");
  Check(owner.DetachAll(ops) && ops.detached.size() == 4,
        "repeated cleanup is idempotent");
}

void TestPartialEgressFailure() {
  FakeOps ops;
  ops.fail_attach_at = 2;
  TcFilterRegistry owner;
  Check(owner.AttachAll({4}, 101, 102, ops) == -EPERM,
        "egress failure must reject incomplete coverage");
  Check(owner.Empty() && ops.filters.empty() && ops.detached.size() == 1,
        "only the successful ingress is rolled back");
}

void TestHookFailureOnSecondInterface() {
  FakeOps ops;
  ops.fail_hook_ifindex = 5;
  TcFilterRegistry owner;
  Check(owner.AttachAll({4, 5}, 101, 102, ops) == -EPERM,
        "second-interface hook failure must reject partial coverage");
  Check(owner.Empty() && ops.filters.empty() && ops.detached.size() == 2,
        "previous complete ingress/egress pair must rollback");
}

void TestAttachErrorWithVerifiedEcho() {
  FakeOps ops;
  ops.fail_attach_at = 2;
  ops.echo_on_attach_failure = true;
  TcFilterRegistry owner;
  Check(owner.AttachAll({4}, 101, 102, ops) == -EIO,
        "error after attach echo still invalidates coverage");
  Check(owner.Empty() && ops.filters.empty() && ops.detached.size() == 2,
        "verified echoed filter is also rolled back");
}

void TestReplacedOrMissingFilterIsNotDetached() {
  FakeOps ops;
  TcFilterRegistry owner;
  Check(owner.AttachAll({4}, 101, 102, ops) == 0, "initial attach");
  const Key replaced = Of(ops.attached[0]);
  ops.filters[replaced] = 999;
  ops.filters.erase(Of(ops.attached[1]));
  Check(owner.DetachAll(ops) && owner.Empty(), "ownership no longer exists");
  Check(ops.filters.size() == 1 && ops.filters.at(replaced) == 999 &&
            ops.detached.empty(),
        "never detach foreign replacement or absent tuple");
}

void TestCleanupRetriesAndBlocksNewAttach() {
  FakeOps ops;
  TcFilterRegistry owner;
  Check(owner.AttachAll({4}, 101, 102, ops) == 0, "initial attach");
  ops.fail_query = true;
  Check(!owner.DetachAll(ops) && owner.Size() == 2 && ops.detached.empty(),
        "unknown ownership must remain pending without destructive cleanup");
  Check(owner.AttachAll({4}, 101, 102, ops) == -EBUSY,
        "do not attach another set while cleanup is incomplete");
  ops.fail_query = false;
  ops.fail_detach = true;
  Check(!owner.DetachAll(ops) && owner.Size() == 2,
        "failed detach must retain records");
  ops.fail_detach = false;
  Check(owner.DetachAll(ops) && owner.Empty() && ops.filters.empty(),
        "later cleanup retries the exact filters");
}

void TestDisappearedInterface() {
  FakeOps ops;
  TcFilterRegistry owner;
  Check(owner.AttachAll({4}, 101, 102, ops) == 0, "initial attach");
  ops.hooks.erase(4);
  ops.filters.clear();
  Check(owner.DetachAll(ops) && owner.Empty() && ops.detached.empty(),
        "interface disappearance safely releases ownership");
}
}  // namespace

int main() {
  TestExactCleanupDoesNotFlushForeignFilters();
  TestPartialEgressFailure();
  TestHookFailureOnSecondInterface();
  TestAttachErrorWithVerifiedEcho();
  TestReplacedOrMissingFilterIsNotDetached();
  TestCleanupRetriesAndBlocksNewAttach();
  TestDisappearedInterface();
  std::cout << "TC filter ownership contract cases passed\n";
}
