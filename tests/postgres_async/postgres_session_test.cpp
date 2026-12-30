// SPDX-License-Identifier: Apache-2.0

#include "postgres_session.h"

#include <gtest/gtest.h>
#include <sys/socket.h>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace a2a::test::postgres_async {
namespace {

namespace asio = boost::asio;
using namespace std::chrono_literals;

constexpr char kDsnEnv[] = "A2A_TEST_POSTGRES_DSN";
constexpr char kSchemaPrefix[] = "a2a_async_research_";
constexpr char kCreateSchema[] = "CREATE SCHEMA ";
constexpr char kDropSchema[] = "DROP SCHEMA IF EXISTS ";
constexpr char kCascade[] = " CASCADE";
constexpr char kSearchPath[] = "SELECT set_config('search_path', $1, false)";
constexpr char kCreateTable[] = "CREATE TABLE tasks (id text PRIMARY KEY, payload text NOT NULL)";
constexpr char kInsert[] = "INSERT INTO tasks VALUES ($1, $2)";
constexpr char kRead[] = "SELECT payload FROM tasks WHERE id = $1";
constexpr char kUpdate[] = "UPDATE tasks SET payload = $2 WHERE id = $1";
constexpr char kPayloadLength[] = "SELECT length($1)";
constexpr char kTakeLock[] = "SELECT pg_advisory_lock(181, 2)";
constexpr char kReleaseLock[] = "SELECT pg_advisory_unlock(181, 2)";
constexpr char kWaitLock[] = "SELECT pg_advisory_xact_lock(181, 2)";
constexpr char kWaiting[] =
    "SELECT coalesce((SELECT wait_event_type = 'Lock' FROM pg_stat_activity WHERE pid = $1), false)";
constexpr char kDisconnected[] = "SELECT NOT EXISTS (SELECT FROM pg_stat_activity WHERE pid = $1)";
constexpr char kTerminate[] = "SELECT pg_terminate_backend($1, 2000)";
constexpr char kDeferOnInsert[] = R"sql(
CREATE FUNCTION wait_at_commit() RETURNS trigger LANGUAGE plpgsql AS
'BEGIN PERFORM pg_advisory_xact_lock(181, 2); RETURN NEW; END';
CREATE CONSTRAINT TRIGGER block_commit AFTER INSERT ON tasks
DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION wait_at_commit();
)sql";
constexpr char kId[] = "research-task";
constexpr char kInitial[] = "working";
constexpr char kUpdated[] = "completed";
constexpr char kTrue[] = "t";
constexpr char kFixtureFailed[] = "PostgreSQL fixture command failed";
constexpr char kDidNotBlock[] = "worker never reached the advisory lock wait";
constexpr char kDidNotDisconnect[] = "server did not release the discarded connection";
constexpr char kShutdownReturnedEarly[] = "shutdown returned while a transaction was waiting";
constexpr auto kBudget = 10s;
constexpr auto kDeadlineBudget = 2s;
constexpr int kSendBufferBytes = 4096;
constexpr std::size_t kLargeParameterBytes = std::size_t{256} * 1024U;
constexpr char kParameterByte = 'x';

void Exec(PGconn* connection, const std::string& sql) {
  QueryResult result(PQexec(connection, sql.c_str()), PQclear);
  if (!result || PQresultStatus(result.get()) != PGRES_COMMAND_OK) {
    throw std::runtime_error(kFixtureFailed);
  }
}

void SetSchema(PGconn* connection, const std::string& schema) {
  const char* value = schema.c_str();
  QueryResult result(PQexecParams(connection, kSearchPath, 1, nullptr, &value, nullptr, nullptr, 0), PQclear);
  if (!result || PQresultStatus(result.get()) != PGRES_TUPLES_OK) {
    throw std::runtime_error(kFixtureFailed);
  }
}

Request CurrentRequest() { return {.deadline = Clock::now() + kBudget, .stop = {}}; }

std::vector<Statement> InsertTask() { return {{.sql = kInsert, .parameters = {kId, kInitial}}}; }

std::vector<Statement> BlockedTransaction() {
  auto statements = InsertTask();
  statements.push_back({kWaitLock, {}});
  return statements;
}

void ExpectValue(const Result& result, const std::string& expected) {
  ASSERT_EQ(result.status, Status::kOk);
  ASSERT_TRUE(result.rows);
  ASSERT_EQ(PQntuples(result.rows.get()), 1);
  EXPECT_EQ(PQgetvalue(result.rows.get(), 0, 0), expected);
}

class PostgresAsyncSession : public testing::Test {
 protected:
  void SetUp() override {
    const char* dsn = std::getenv(kDsnEnv);
    if (dsn == nullptr || *dsn == '\0') {
      GTEST_SKIP() << kDsnEnv;
    }
    admin_.reset(PQconnectdb(dsn));
    Connection worker(PQconnectdb(dsn), PQfinish);
    Connection observer(PQconnectdb(dsn), PQfinish);
    ASSERT_EQ(PQstatus(admin_.get()), CONNECTION_OK);
    ASSERT_EQ(PQstatus(worker.get()), CONNECTION_OK);
    ASSERT_EQ(PQstatus(observer.get()), CONNECTION_OK);
    schema_ = kSchemaPrefix + std::to_string(PQbackendPID(admin_.get()));
    Exec(admin_.get(), kCreateSchema + schema_);
    SetSchema(admin_.get(), schema_);
    SetSchema(worker.get(), schema_);
    SetSchema(observer.get(), schema_);
    Exec(admin_.get(), kCreateTable);

    ASSERT_EQ(setsockopt(PQsocket(worker.get()), SOL_SOCKET, SO_SNDBUF, &kSendBufferBytes, sizeof(kSendBufferBytes)),
              0);
    worker_pid_ = std::to_string(PQbackendPID(worker.get()));
    worker_ = std::make_unique<Session>(io_.get_executor(), std::move(worker));
    observer_ = std::make_unique<Session>(io_.get_executor(), std::move(observer));
  }

  void TearDown() override {
    worker_.reset();
    observer_.reset();
    if (!schema_.empty()) {
      Exec(admin_.get(), (kDropSchema + schema_).append(kCascade));
    }
  }

  Result Run(asio::awaitable<Result> operation) {
    io_.restart();
    auto result = asio::co_spawn(io_, std::move(operation), asio::use_future);
    io_.run();
    return result.get();
  }

  asio::awaitable<void> WaitForLock() {
    const auto request = CurrentRequest();
    for (;;) {
      Statement waiting{.sql = kWaiting, .parameters = {worker_pid_}};
      auto result = co_await observer_->Lookup(std::move(waiting), request);
      if (result.status != Status::kOk) {
        throw std::runtime_error(kDidNotBlock);
      }
      if (std::string_view(PQgetvalue(result.rows.get(), 0, 0)) == kTrue) {
        co_return;
      }
    }
  }

  Result WhileBlocked(asio::awaitable<Result> operation, asio::awaitable<void> control) {
    if (Run(observer_->Lookup({.sql = kTakeLock, .parameters = {}}, CurrentRequest())).status != Status::kOk) {
      throw std::runtime_error(kFixtureFailed);
    }
    io_.restart();
    auto result = asio::co_spawn(io_, std::move(operation), asio::use_future);
    auto controller = asio::co_spawn(io_, std::move(control), asio::use_future);
    io_.run();
    controller.get();
    if (shutdown_.valid()) {
      shutdown_.get();
    }
    return result.get();
  }

  void ExpectTaskAbsent() {
    const auto result = Run(observer_->Lookup({.sql = kRead, .parameters = {kId}}, CurrentRequest()));
    ASSERT_EQ(result.status, Status::kOk);
    ASSERT_TRUE(result.rows);
    EXPECT_EQ(PQntuples(result.rows.get()), 0);
  }

  asio::awaitable<void> ReleaseLock() {
    auto result = co_await observer_->Lookup({.sql = kReleaseLock, .parameters = {}}, CurrentRequest());
    ExpectValue(result, kTrue);
  }

  asio::awaitable<void> WaitForDisconnect() {
    co_await ReleaseLock();
    const auto request = CurrentRequest();
    for (;;) {
      Statement disconnected{.sql = kDisconnected, .parameters = {worker_pid_}};
      auto result = co_await observer_->Lookup(std::move(disconnected), request);
      if (result.status != Status::kOk) {
        throw std::runtime_error(kDidNotDisconnect);
      }
      if (std::string_view(PQgetvalue(result.rows.get(), 0, 0)) == kTrue) {
        co_return;
      }
    }
  }

  void ReleaseAndObserveDisconnect() {
    io_.restart();
    auto disconnected = asio::co_spawn(io_, WaitForDisconnect(), asio::use_future);
    io_.run();
    disconnected.get();
  }

  asio::awaitable<void> Cancel(std::stop_source& source) {
    co_await WaitForLock();
    auto result = co_await worker_->Lookup({.sql = kRead, .parameters = {kId}}, CurrentRequest());
    EXPECT_EQ(result.status, Status::kBusy);
    const std::jthread cancelling([&source] { source.request_stop(); });
  }

  asio::awaitable<void> Terminate() {
    co_await WaitForLock();
    ExpectValue(co_await TerminateBackend(), kTrue);
  }

  asio::awaitable<Result> TerminateBackend() {
    Statement terminate{.sql = kTerminate, .parameters = {worker_pid_}};
    return observer_->Lookup(std::move(terminate), CurrentRequest());
  }

  asio::awaitable<void> ShutdownDuringTransaction(bool terminate_backend) {
    co_await WaitForLock();
    shutdown_ = asio::co_spawn(io_, worker_->Shutdown(), asio::use_future);
    co_await asio::post(asio::use_awaitable);
    auto result = co_await worker_->Lookup({.sql = kRead, .parameters = {kId}}, CurrentRequest());
    EXPECT_EQ(result.status, Status::kClosed);
    if (shutdown_.wait_for(0s) == std::future_status::ready) {
      throw std::runtime_error(kShutdownReturnedEarly);
    }
    if (terminate_backend) {
      ExpectValue(co_await TerminateBackend(), kTrue);
    } else {
      co_await ReleaseLock();
    }
  }

  asio::io_context io_{1};
  Connection admin_{nullptr, PQfinish};
  std::unique_ptr<Session> worker_;
  std::unique_ptr<Session> observer_;

 private:
  std::string schema_;
  std::string worker_pid_;
  std::future<void> shutdown_;
};

TEST_F(PostgresAsyncSession, WritesLooksUpAndUpdatesWithinOneTransaction) {
  EXPECT_EQ(Run(worker_->Transaction(InsertTask(), CurrentRequest())).status, Status::kOk);
  ExpectValue(Run(worker_->Lookup({.sql = kRead, .parameters = {kId}}, CurrentRequest())), kInitial);
  std::vector<Statement> transaction{{.sql = kUpdate, .parameters = {kId, kUpdated}},
                                     {.sql = kRead, .parameters = {kId}}};
  ExpectValue(Run(worker_->Transaction(std::move(transaction), CurrentRequest())), kUpdated);
  ExpectValue(Run(observer_->Lookup({.sql = kRead, .parameters = {kId}}, CurrentRequest())), kUpdated);
}

TEST_F(PostgresAsyncSession, FlushesLargeParameters) {
  Statement query{.sql = kPayloadLength, .parameters = {std::string(kLargeParameterBytes, kParameterByte)}};
  ExpectValue(Run(worker_->Lookup(std::move(query), CurrentRequest())), std::to_string(kLargeParameterBytes));
}

TEST_F(PostgresAsyncSession, RollsBackSqlErrorBeforeReusingLease) {
  std::vector<Statement> duplicate{{.sql = kInsert, .parameters = {kId, kInitial}},
                                   {.sql = kInsert, .parameters = {kId, kUpdated}}};
  EXPECT_EQ(Run(worker_->Transaction(std::move(duplicate), CurrentRequest())).status, Status::kSqlError);
  ExpectTaskAbsent();
  EXPECT_EQ(Run(worker_->Transaction(InsertTask(), CurrentRequest())).status, Status::kOk);
}

TEST_F(PostgresAsyncSession, RejectsPreCancelledAndExpiredWorkWithoutDiscardingLease) {
  std::stop_source stop;
  stop.request_stop();
  const Request cancelled{.deadline = Clock::now() + kBudget, .stop = stop.get_token()};
  const Request expired{.deadline = Clock::now(), .stop = {}};
  EXPECT_EQ(Run(worker_->Transaction(InsertTask(), cancelled)).status, Status::kCancelled);
  EXPECT_EQ(Run(worker_->Transaction(InsertTask(), expired)).status, Status::kDeadlineExceeded);
  ExpectTaskAbsent();
  EXPECT_EQ(Run(worker_->Transaction(InsertTask(), CurrentRequest())).status, Status::kOk);
}

TEST_F(PostgresAsyncSession, RejectsUnrelatedWorkAndDiscardsCancelledTransaction) {
  std::stop_source stop;
  const Request request{.deadline = Clock::now() + kBudget, .stop = stop.get_token()};
  EXPECT_EQ(WhileBlocked(worker_->Transaction(BlockedTransaction(), request), Cancel(stop)).status, Status::kCancelled);
  ReleaseAndObserveDisconnect();
  ExpectTaskAbsent();
  EXPECT_EQ(Run(worker_->Lookup({kRead, {kId}}, CurrentRequest())).status, Status::kClosed);
}

TEST_F(PostgresAsyncSession, DiscardsTransactionAtDeadline) {
  const Request request{.deadline = Clock::now() + kDeadlineBudget, .stop = {}};
  EXPECT_EQ(WhileBlocked(worker_->Transaction(BlockedTransaction(), request), WaitForLock()).status,
            Status::kDeadlineExceeded);
  ReleaseAndObserveDisconnect();
  ExpectTaskAbsent();
  EXPECT_EQ(Run(worker_->Lookup({kRead, {kId}}, CurrentRequest())).status, Status::kClosed);
}

TEST_F(PostgresAsyncSession, DiscardsConnectionLostDuringTransaction) {
  EXPECT_EQ(WhileBlocked(worker_->Transaction(BlockedTransaction(), CurrentRequest()), Terminate()).status,
            Status::kConnectionLost);
  ExpectTaskAbsent();
  EXPECT_EQ(Run(worker_->Lookup({kRead, {kId}}, CurrentRequest())).status, Status::kClosed);
}

TEST_F(PostgresAsyncSession, ReportsUnknownOutcomeWhenCommitResponseIsLost) {
  Exec(admin_.get(), kDeferOnInsert);
  EXPECT_EQ(WhileBlocked(worker_->Transaction(InsertTask(), CurrentRequest()), Terminate()).status,
            Status::kCommitUnknown);
  ExpectTaskAbsent();
}

TEST_F(PostgresAsyncSession, ShutdownWaitsForTransactionAndClosesAdmission) {
  EXPECT_EQ(WhileBlocked(worker_->Transaction(BlockedTransaction(), CurrentRequest()), ShutdownDuringTransaction(false))
                .status,
            Status::kOk);
  ExpectValue(Run(observer_->Lookup({.sql = kRead, .parameters = {kId}}, CurrentRequest())), kInitial);
  EXPECT_EQ(Run(worker_->Lookup({kRead, {kId}}, CurrentRequest())).status, Status::kClosed);
}

TEST_F(PostgresAsyncSession, ShutdownCompletesAfterConnectionLoss) {
  EXPECT_EQ(WhileBlocked(worker_->Transaction(BlockedTransaction(), CurrentRequest()), ShutdownDuringTransaction(true))
                .status,
            Status::kConnectionLost);
  ExpectTaskAbsent();
}

}  // namespace
}  // namespace a2a::test::postgres_async
