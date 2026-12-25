#pragma once

#include <array>
#include <charconv>
#include <cstdint>
#include <istream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include <net/if.h>

namespace monitor {
struct NetRawSample {
  std::string name;
  std::uint64_t rcv_bytes = 0;
  std::uint64_t rcv_packets = 0;
  std::uint64_t snd_bytes = 0;
  std::uint64_t snd_packets = 0;
  std::uint64_t err_in = 0;
  std::uint64_t err_out = 0;
  std::uint64_t drop_in = 0;
  std::uint64_t drop_out = 0;
};

namespace detail {
// Linux IFNAMSIZ plus sixteen uint64 decimal fields and padding fit well
// below this bound. Fixed buffers reject malformed overlong procfs rows.
constexpr std::size_t kMaxNetDevLine = 1024;

inline constexpr std::string_view kNetDevSpace = " \t\r\n\v\f";

inline std::string_view TrimNetDev(std::string_view value) {
  const auto first = value.find_first_not_of(kNetDevSpace);
  if (first == std::string_view::npos) return {};
  return value.substr(first, value.find_last_not_of(kNetDevSpace) - first + 1);
}

inline std::string_view NextNetDevField(std::string_view* value) {
  *value = TrimNetDev(*value);
  const auto end = value->find_first_of(kNetDevSpace);
  const auto token = value->substr(0, end);
  *value = end == std::string_view::npos ? std::string_view{}
                                        : value->substr(end);
  return token;
}

inline bool ParseNetDevUnsigned(std::string_view token,
                                std::uint64_t* value) {
  if (token.empty()) return false;
  const auto result = std::from_chars(token.data(), token.data() + token.size(),
                                      *value);
  return result.ec == std::errc() && result.ptr == token.data() + token.size();
}

enum class NetDevReadStatus { kLine, kEnd, kError };

inline NetDevReadStatus ReadBoundedNetDevLine(std::istream& input,
                                             std::string* line) {
  std::array<char, kMaxNetDevLine + 2> buffer{};
  input.getline(buffer.data(), static_cast<std::streamsize>(buffer.size()));
  const auto count = input.gcount();
  if (input.bad()) return NetDevReadStatus::kError;
  if (input.fail()) {
    return input.eof() && count == 0 ? NetDevReadStatus::kEnd
                                      : NetDevReadStatus::kError;
  }
  // gcount includes the newline delimiter when one was consumed.
  const auto length = count - (input.eof() ? 0 : 1);
  if (length < 0 || static_cast<std::size_t>(length) > kMaxNetDevLine) {
    return NetDevReadStatus::kError;
  }
  line->assign(buffer.data(), static_cast<std::size_t>(length));
  if (line->find('\0') != std::string::npos) return NetDevReadStatus::kError;
  return NetDevReadStatus::kLine;
}

inline bool MatchNetDevFields(std::string_view actual,
                              std::string_view expected) {
  while (!(actual = TrimNetDev(actual)).empty()) {
    if (NextNetDevField(&actual) != NextNetDevField(&expected)) return false;
  }
  return TrimNetDev(expected).empty();
}

inline bool MatchNetDevHeader(std::string_view line, std::string_view label,
                              std::string_view receive,
                              std::string_view transmit) {
  const auto first = line.find('|');
  if (first == std::string_view::npos) return false;
  const auto second = line.find('|', first + 1);
  if (second == std::string_view::npos) return false;
  return MatchNetDevFields(line.substr(0, first), label) &&
         MatchNetDevFields(line.substr(first + 1, second - first - 1),
                           receive) &&
         MatchNetDevFields(line.substr(second + 1), transmit);
}
}  // namespace detail

inline bool ParseNetDevLine(std::string_view line, NetRawSample* out) {
  if (!out || line.size() > detail::kMaxNetDevLine ||
      line.find('\0') != std::string_view::npos) return false;
  const auto colon = line.find(':');
  if (colon == std::string_view::npos) return false;
  const auto name = detail::TrimNetDev(line.substr(0, colon));
  // Kernel interface names are at most IFNAMSIZ-1 bytes, without whitespace
  // or slash; do not accidentally accept an ambiguous/truncated row.
  if (name.empty() || name.size() >= IFNAMSIZ || name == "." || name == ".." ||
      name.find_first_of(detail::kNetDevSpace) != std::string_view::npos ||
      name.find('/') != std::string_view::npos) return false;

  auto values = line.substr(colon + 1);
  std::array<std::uint64_t, 16> fields{};
  for (auto& value : fields) {
    if (!detail::ParseNetDevUnsigned(detail::NextNetDevField(&values),
                                     &value)) return false;
  }
  if (!detail::TrimNetDev(values).empty()) return false;

  NetRawSample sample;
  sample.name = name;
  sample.rcv_bytes = fields[0];
  sample.rcv_packets = fields[1];
  sample.err_in = fields[2];
  sample.drop_in = fields[3];
  sample.snd_bytes = fields[8];
  sample.snd_packets = fields[9];
  sample.err_out = fields[10];
  sample.drop_out = fields[11];
  *out = std::move(sample);
  return true;
}

// Consume a single /proc/net/dev stream. Publish only a complete, validated
// snapshot; never silently retain an early row when a later row is corrupt.
inline bool ReadNetDevSnapshot(std::istream& input,
                               std::vector<NetRawSample>* out) {
  if (!out) return false;
  using detail::NetDevReadStatus;
  std::string line;
  if (detail::ReadBoundedNetDevLine(input, &line) != NetDevReadStatus::kLine ||
      !detail::MatchNetDevHeader(line, "Inter-", "Receive", "Transmit")) {
    return false;
  }
  if (detail::ReadBoundedNetDevLine(input, &line) != NetDevReadStatus::kLine ||
      !detail::MatchNetDevHeader(
          line, "face", "bytes packets errs drop fifo frame compressed multicast",
          "bytes packets errs drop fifo colls carrier compressed")) {
    return false;
  }

  std::vector<NetRawSample> snapshot;
  std::unordered_set<std::string> names;
  for (;;) {
    const auto status = detail::ReadBoundedNetDevLine(input, &line);
    if (status == NetDevReadStatus::kEnd) break;
    if (status == NetDevReadStatus::kError) return false;
    if (detail::TrimNetDev(line).empty()) continue;
    NetRawSample sample;
    if (!ParseNetDevLine(line, &sample) || !names.insert(sample.name).second) {
      return false;
    }
    snapshot.push_back(std::move(sample));
  }
  if (snapshot.empty()) return false;
  *out = std::move(snapshot);
  return true;
}
}  // namespace monitor
