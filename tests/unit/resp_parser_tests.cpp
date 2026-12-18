#include "../test_harness.h"

#include "veloxdb/protocol/resp.h"

using veloxdb::resp::ParseStatus;

void register_resp_parser_tests(TestSuite& suite) {
  suite.add("RESP parses simple array command", [] {
    veloxdb::resp::Parser parser({1024, 16, 1024});
    require(parser.append("*1\r\n$4\r\nPING\r\n"), "append failed");
    auto result = parser.next_command();
    require_eq(result.status, ParseStatus::Ok, "expected command");
    require_eq(result.command.args.size(), size_t{1}, "arg count");
    require_eq(result.command.args[0], std::string("PING"), "arg value");
  });

  suite.add("RESP handles partial input", [] {
    veloxdb::resp::Parser parser({1024, 16, 1024});
    require(parser.append("*2\r\n$4\r\nPING\r\n"), "append failed");
    require_eq(parser.next_command().status, ParseStatus::NeedMore, "expected partial");
    require(parser.append("$5\r\nhello\r\n"), "append failed");
    auto result = parser.next_command();
    require_eq(result.status, ParseStatus::Ok, "expected complete command");
    require_eq(result.command.args[1], std::string("hello"), "message");
  });

  suite.add("RESP handles multiple commands in one packet", [] {
    veloxdb::resp::Parser parser({1024, 16, 1024});
    require(parser.append("*1\r\n$4\r\nPING\r\n*2\r\n$4\r\nECHO\r\n$2\r\nhi\r\n"), "append failed");
    require_eq(parser.next_command().command.args[0], std::string("PING"), "first");
    auto second = parser.next_command();
    require_eq(second.status, ParseStatus::Ok, "second status");
    require_eq(second.command.args[0], std::string("ECHO"), "second command");
    require_eq(second.command.args[1], std::string("hi"), "second arg");
  });

  suite.add("RESP drains pipelined commands and frees consumed space on append", [] {
    // 40 commands of 22 bytes need 880 bytes; the limit applies only to unparsed bytes.
    veloxdb::resp::Parser parser({256, 16, 64});
    size_t parsed = 0;
    for (int round = 0; round < 8; ++round) {
      std::string batch;
      for (int i = 0; i < 5; ++i) {
        batch += "*2\r\n$3\r\nGET\r\n$4\r\nk" + std::to_string(round) + std::to_string(i) + "x\r\n";
      }
      require(parser.append(batch), "append within limit after draining");
      for (;;) {
        auto result = parser.next_command();
        if (result.status == ParseStatus::NeedMore) {
          break;
        }
        require_eq(result.status, ParseStatus::Ok, "command parses");
        require_eq(result.command.args[1],
                   "k" + std::to_string(round) + std::to_string(parsed % 5) + "x", "order kept");
        ++parsed;
      }
      require_eq(parser.buffered_bytes(), size_t{0}, "fully drained");
    }
    require_eq(parsed, size_t{40}, "all commands parsed");
  });

  suite.add("RESP keeps a partial command across appends after draining", [] {
    veloxdb::resp::Parser parser({64, 16, 64});
    require(parser.append("*1\r\n$4\r\nPING\r\n*1\r\n$4\r\nPI"), "append");
    require_eq(parser.next_command().status, ParseStatus::Ok, "first command");
    require_eq(parser.next_command().status, ParseStatus::NeedMore, "partial second");
    require_eq(parser.buffered_bytes(), size_t{10}, "only the partial command is buffered");
    require(parser.append("NG\r\n"), "append rest");
    auto result = parser.next_command();
    require_eq(result.status, ParseStatus::Ok, "second command");
    require_eq(result.command.raw, std::string("*1\r\n$4\r\nPING\r\n"), "raw bytes");
  });

  suite.add("RESP measures request size from the current command", [] {
    // The second command (41 bytes) fits the 48-byte limit on its own but would end past byte
    // 48 if counted from the start of the buffer, behind the first command.
    veloxdb::resp::Parser parser({48, 16, 64});
    const std::string second = "*1\r\n$30\r\n" + std::string(30, 'a') + "\r\n";
    require(parser.append("*1\r\n$4\r\nPING\r\n" + second.substr(0, 20)), "append");
    require_eq(parser.next_command().status, ParseStatus::Ok, "first command");
    require_eq(parser.next_command().status, ParseStatus::NeedMore,
               "second is partial, not too big");
    require(parser.append(second.substr(20)), "append rest");
    auto result = parser.next_command();
    require_eq(result.status, ParseStatus::Ok, "second command");
    require_eq(result.command.args[0], std::string(30, 'a'), "second value");
  });

  suite.add("RESP rejects invalid bulk length", [] {
    veloxdb::resp::Parser parser({1024, 16, 1024});
    require(parser.append("$-2\r\n"), "append failed");
    require_eq(parser.next_value().status, ParseStatus::Error, "expected error");
  });

  suite.add("RESP rejects invalid array length", [] {
    veloxdb::resp::Parser parser({1024, 16, 1024});
    require(parser.append("*-2\r\n"), "append failed");
    require_eq(parser.next_value().status, ParseStatus::Error, "expected error");
  });

  suite.add("RESP rejects oversized bulk string", [] {
    veloxdb::resp::Parser parser({1024, 16, 4});
    require(parser.append("$5\r\nhello\r\n"), "append failed");
    require_eq(parser.next_value().status, ParseStatus::Error, "expected oversized error");
  });

  suite.add("RESP supports empty array command", [] {
    veloxdb::resp::Parser parser({1024, 16, 1024});
    require(parser.append("*0\r\n"), "append failed");
    auto result = parser.next_command();
    require_eq(result.status, ParseStatus::Ok, "expected empty command");
    require(result.command.args.empty(), "expected empty args");
  });

  suite.add("RESP supports inline command input", [] {
    veloxdb::resp::Parser parser({1024, 16, 1024});
    require(parser.append("PING hello\r\n"), "append failed");
    auto result = parser.next_command();
    require_eq(result.status, ParseStatus::Ok, "inline status");
    require_eq(result.command.args[0], std::string("PING"), "inline command");
    require_eq(result.command.args[1], std::string("hello"), "inline arg");
  });

  suite.add("RESP rejects malformed bulk CRLF", [] {
    veloxdb::resp::Parser parser({1024, 16, 1024});
    require(parser.append("$3\r\nabc\rx"), "append failed");
    require_eq(parser.next_value().status, ParseStatus::Error, "expected malformed CRLF");
  });
}
