#pragma once

#include "veloxdb/config/config.h"
#include "veloxdb/util/status.h"

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace veloxdb {

struct RespFileReadResult {
  Status status{Status::ok()};
  size_t commands{0};
  // Bytes after the last complete command, e.g. a write cut short by a crash.
  bool partial_tail{false};
};

using RespCommandCallback = std::function<Status(const std::vector<std::string>&)>;

// Streams the RESP commands in a file, from start_offset, to on_command. The file is read in
// bounded chunks, so it may be far larger than protocol.max_request_bytes; each single command
// must still fit within that limit. Stops at the first parse error or callback failure.
RespFileReadResult read_resp_commands(const std::string& path, size_t start_offset,
                                      const ProtocolConfig& protocol,
                                      const RespCommandCallback& on_command);

} // namespace veloxdb
