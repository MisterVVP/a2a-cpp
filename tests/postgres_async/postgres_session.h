// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <libpq-fe.h>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <chrono>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

#include "a2a/core/non_copyable.h"

namespace a2a::test::postgres_async {

using Connection = std::unique_ptr<PGconn, decltype(&PQfinish)>;
using QueryResult = std::unique_ptr<PGresult, decltype(&PQclear)>;

struct Statement {
  std::string sql;
  std::vector<std::string> parameters;
};

using Clock = std::chrono::steady_clock;

struct Request {
  Clock::time_point deadline;
  std::stop_token stop;
};

enum class Status { kOk, kBusy, kClosed, kSqlError, kConnectionLost, kCancelled, kDeadlineExceeded, kCommitUnknown };

struct Result {
  Status status;
  QueryResult rows{nullptr, PQclear};
};

class Session final : private core::NonCopyableOrMovable {
 public:
  Session(boost::asio::any_io_executor executor, Connection connection);

  [[nodiscard]] boost::asio::awaitable<Result> Lookup(Statement statement, Request request);
  [[nodiscard]] boost::asio::awaitable<Result> Transaction(std::vector<Statement> statements, Request request);
  boost::asio::awaitable<void> Shutdown();

 private:
  class Lease;

  [[nodiscard]] boost::asio::awaitable<Result> Run(std::vector<Statement> statements, Request request,
                                                   bool transaction);

  boost::asio::awaitable<void> Close();

  const boost::asio::strand<boost::asio::any_io_executor> executor_;
  std::optional<boost::asio::steady_timer> idle_;
  Connection connection_;
  bool leased_{false};
  bool closing_{false};
};

}  // namespace a2a::test::postgres_async
