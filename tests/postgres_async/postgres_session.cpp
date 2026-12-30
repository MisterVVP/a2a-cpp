// SPDX-License-Identifier: Apache-2.0

#include "postgres_session.h"

#include <fcntl.h>
#include <unistd.h>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/posix/stream_descriptor.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <variant>

namespace a2a::test::postgres_async {
namespace {

namespace asio = boost::asio;
using namespace asio::experimental::awaitable_operators;

constexpr auto kRollbackBudget = std::chrono::seconds(2);
constexpr char kBegin[] = "BEGIN";
constexpr char kCommit[] = "COMMIT";
constexpr char kRollback[] = "ROLLBACK";
constexpr char kInvalidConnection[] = "PostgreSQL session requires an idle connection in non-blocking mode";

using Descriptor = asio::posix::stream_descriptor;

std::optional<Status> Interrupted(const Request& request) {
  if (request.stop.stop_requested()) {
    return Status::kCancelled;
  }
  if (Clock::now() >= request.deadline) {
    return Status::kDeadlineExceeded;
  }
  return std::nullopt;
}

asio::awaitable<boost::system::error_code> WaitReady(Descriptor& socket, bool flushing) {
  if (flushing) {
    auto ready = co_await (socket.async_wait(Descriptor::wait_read, asio::as_tuple(asio::use_awaitable)) ||
                           socket.async_wait(Descriptor::wait_write, asio::as_tuple(asio::use_awaitable)));
    co_return std::visit([](const auto& result) { return std::get<0>(result); }, ready);
  }
  auto [error] = co_await socket.async_wait(Descriptor::wait_read, asio::as_tuple(asio::use_awaitable));
  co_return error;
}

asio::awaitable<std::optional<Status>> WaitForProgress(Descriptor& socket, asio::steady_timer& timer,
                                                       const Request& request, bool flushing) {
  auto ready = co_await (WaitReady(socket, flushing) || timer.async_wait(asio::as_tuple(asio::use_awaitable)));
  if (auto interrupted = Interrupted(request)) {
    co_return interrupted;
  }
  const auto* error = std::get_if<0>(&ready);
  co_return error != nullptr && !*error ? std::nullopt : std::optional{Status::kConnectionLost};
}

asio::awaitable<Result> Drain(PGconn* connection, Descriptor& socket, asio::steady_timer& timer,
                              const Request& request) {
  QueryResult rows(nullptr, PQclear);
  while (true) {
    const int flushed = PQflush(connection);
    if (flushed < 0 || PQconsumeInput(connection) == 0) {
      co_return Result{.status = Status::kConnectionLost};
    }
    if (flushed == 0 && PQisBusy(connection) == 0) {
      QueryResult next(PQgetResult(connection), PQclear);
      if (!next) {
        break;
      }
      const auto status = PQresultStatus(next.get());
      if (rows || (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK && status != PGRES_FATAL_ERROR)) {
        co_return Result{.status = Status::kConnectionLost};
      }
      rows = std::move(next);
      continue;
    }
    if (auto error = co_await WaitForProgress(socket, timer, request, flushed != 0)) {
      co_return Result{.status = *error};
    }
  }
  if (!rows || PQstatus(connection) != CONNECTION_OK) {
    co_return Result{.status = Status::kConnectionLost};
  }
  const auto status = PQresultStatus(rows.get()) == PGRES_FATAL_ERROR ? Status::kSqlError : Status::kOk;
  co_return Result{.status = status, .rows = std::move(rows)};
}

asio::awaitable<Result> Exchange(Connection& connection, const Statement& statement, const Request& request) {
  if (auto interrupted = Interrupted(request)) {
    co_return Result{.status = *interrupted};
  }
  if (!std::in_range<int>(statement.parameters.size())) {
    co_return Result{.status = Status::kSqlError};
  }
  const auto executor = co_await asio::this_coro::executor;
  Descriptor socket(executor);
  const int descriptor = fcntl(PQsocket(connection.get()), F_DUPFD_CLOEXEC, 0);
  if (descriptor < 0) {
    connection.reset();
    co_return Result{.status = Status::kConnectionLost};
  }
  try {
    socket.assign(descriptor);
  } catch (const boost::system::system_error&) {
    static_cast<void>(close(descriptor));
    connection.reset();
    co_return Result{.status = Status::kConnectionLost};
  }

  auto timer = std::make_shared<asio::steady_timer>(executor, request.deadline);
  std::stop_callback stop(request.stop, [executor, weak_timer = std::weak_ptr(timer)] {
    asio::post(executor, [weak_timer] {
      if (auto pending = weak_timer.lock()) {
        pending->expires_at(Clock::now());
      }
    });
  });
  std::vector<const char*> parameters;
  parameters.reserve(statement.parameters.size());
  for (const auto& value : statement.parameters) {
    parameters.push_back(value.c_str());
  }
  if (PQsendQueryParams(connection.get(), statement.sql.c_str(), static_cast<int>(parameters.size()), nullptr,
                        parameters.data(), nullptr, nullptr, 0) == 0) {
    connection.reset();
    co_return Result{.status = Status::kConnectionLost};
  }
  auto result = co_await Drain(connection.get(), socket, *timer, request);
  if (result.status != Status::kOk && result.status != Status::kSqlError) {
    connection.reset();
  }
  co_return result;
}

asio::awaitable<void> Rollback(Connection& connection) {
  if (connection && PQtransactionStatus(connection.get()) != PQTRANS_IDLE) {
    const Request cleanup{.deadline = Clock::now() + kRollbackBudget, .stop = {}};
    const Statement rollback{.sql = kRollback, .parameters = {}};
    const auto result = co_await Exchange(connection, rollback, cleanup);
    if (result.status != Status::kOk) {
      connection.reset();
    }
  }
}

asio::awaitable<Result> RunTransaction(Connection& connection, const std::vector<Statement>& statements,
                                       const Request& request) {
  const Statement begin{.sql = kBegin, .parameters = {}};
  auto result = co_await Exchange(connection, begin, request);
  if (result.status != Status::kOk) {
    co_return result;
  }
  for (const auto& statement : statements) {
    result = co_await Exchange(connection, statement, request);
    if (result.status != Status::kOk) {
      co_await Rollback(connection);
      co_return result;
    }
  }
  const Statement commit{.sql = kCommit, .parameters = {}};
  auto committed = co_await Exchange(connection, commit, request);
  if (committed.status != Status::kOk) {
    if (!connection) {
      co_return Result{.status = Status::kCommitUnknown};
    }
    co_await Rollback(connection);
    co_return committed;
  }
  co_return result;
}

}  // namespace

class Session::Lease final : private core::NonCopyableOrMovable {
 public:
  explicit Lease(Session& owner) noexcept : owner_(owner), connection_(std::move(owner.connection_)) {
    owner_.leased_ = true;
  }

  ~Lease() {
    if (!owner_.closing_ && connection_ && PQtransactionStatus(connection_.get()) == PQTRANS_IDLE) {
      owner_.connection_ = std::move(connection_);
    }
    connection_.reset();
    owner_.leased_ = false;
    owner_.idle_.reset();
  }

  [[nodiscard]] Connection& Get() noexcept { return connection_; }

 private:
  Session& owner_;
  Connection connection_;
};

Session::Session(asio::any_io_executor executor, Connection connection)
    : executor_(asio::make_strand(std::move(executor))), connection_(std::move(connection)) {
  if (!connection_ || PQstatus(connection_.get()) != CONNECTION_OK ||
      PQtransactionStatus(connection_.get()) != PQTRANS_IDLE || PQsetnonblocking(connection_.get(), 1) != 0) {
    throw std::invalid_argument(kInvalidConnection);
  }
}

asio::awaitable<Result> Session::Lookup(Statement statement, Request request) {
  std::vector<Statement> statements;
  statements.push_back(std::move(statement));
  return asio::co_spawn(executor_, Run(std::move(statements), std::move(request), false), asio::use_awaitable);
}

asio::awaitable<Result> Session::Transaction(std::vector<Statement> statements, Request request) {
  return asio::co_spawn(executor_, Run(std::move(statements), std::move(request), true), asio::use_awaitable);
}

asio::awaitable<Result> Session::Run(std::vector<Statement> statements, Request request, bool transaction) {
  if (closing_) {
    co_return Result{.status = Status::kClosed};
  }
  if (leased_) {
    co_return Result{.status = Status::kBusy};
  }
  if (!connection_) {
    co_return Result{.status = Status::kClosed};
  }
  Lease lease(*this);

  if (transaction) {
    co_return co_await RunTransaction(lease.Get(), statements, request);
  }
  co_return co_await Exchange(lease.Get(), statements.front(), request);
}

asio::awaitable<void> Session::Shutdown() {
  return asio::co_spawn(executor_, [this] { return Close(); }, asio::use_awaitable);
}

asio::awaitable<void> Session::Close() {
  closing_ = true;
  if (leased_) {
    if (!idle_) {
      idle_.emplace(executor_, Clock::time_point::max());
    }
    co_await idle_->async_wait(asio::as_tuple(asio::use_awaitable));
  }
  connection_.reset();
}

}  // namespace a2a::test::postgres_async
