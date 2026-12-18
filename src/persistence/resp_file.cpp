#include "veloxdb/persistence/resp_file.h"

#include "veloxdb/protocol/resp.h"

#include <algorithm>
#include <fstream>

namespace veloxdb {
namespace {

constexpr size_t kReadChunkBytes = 1024 * 1024;

} // namespace

RespFileReadResult read_resp_commands(const std::string& path, size_t start_offset,
                                      const ProtocolConfig& protocol,
                                      const RespCommandCallback& on_command) {
  RespFileReadResult result;
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    result.status = Status::io_error("failed to open " + path);
    return result;
  }
  in.seekg(static_cast<std::streamoff>(start_offset));
  if (!in) {
    result.status = Status::io_error("failed to seek in " + path);
    return result;
  }

  resp::Parser parser(resp::parser_options_from_config(protocol));
  std::string chunk;
  for (;;) {
    for (;;) {
      resp::CommandParseResult parsed = parser.next_command();
      if (parsed.status == resp::ParseStatus::NeedMore) {
        break;
      }
      if (parsed.status == resp::ParseStatus::Error) {
        result.status = Status::protocol_error(parsed.error);
        return result;
      }
      result.status = on_command(parsed.command.args);
      if (!result.status) {
        return result;
      }
      ++result.commands;
    }

    const size_t room = protocol.max_request_bytes - parser.buffered_bytes();
    if (room == 0) {
      result.status = Status::resource_exhausted("a command in " + path +
                                                 " exceeds protocol.max_request_bytes");
      return result;
    }
    chunk.resize(std::min(kReadChunkBytes, room));
    in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    const auto got = static_cast<size_t>(in.gcount());
    if (got == 0) {
      break;
    }
    result.status = parser.append(std::string_view(chunk.data(), got));
    if (!result.status) {
      return result;
    }
  }
  if (in.bad()) {
    result.status = Status::io_error("failed to read " + path);
    return result;
  }
  result.partial_tail = parser.buffered_bytes() != 0;
  return result;
}

} // namespace veloxdb
