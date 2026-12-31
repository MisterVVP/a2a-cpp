// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <array>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/use_future.hpp>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <future>
#include <iostream>
#include <latch>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "postgres_session.h"

namespace a2a::test::postgres_async {
namespace {

namespace asio = boost::asio;
using namespace std::chrono_literals;
using Milliseconds = std::chrono::duration<double, std::milli>;

constexpr char kDsnEnv[] = "A2A_TEST_POSTGRES_DSN";
constexpr char kFixtureError[] = "PostgreSQL comparison fixture failed";
constexpr char kCancelError[] = "PostgreSQL cancellation did not reach the expected state";
constexpr char kUsage[] =
    "usage: postgres_async_comparison sync|async lookup|write|transaction|hot_transaction|slow_lookup|cancel "
    "requests concurrency pool warmup";
constexpr char kSchemaPrefix[] = "a2a_async_comparison_";
constexpr char kCreateSchema[] = "CREATE SCHEMA ";
constexpr char kDropSchema[] = "DROP SCHEMA IF EXISTS ";
constexpr char kCascade[] = " CASCADE";
constexpr char kSearchPath[] = "SELECT set_config('search_path', $1, false)";
constexpr char kWorkerSettings[] =
    "SELECT set_config('search_path', $1, false), set_config('application_name', $1, false), "
    "set_config('statement_timeout', '10s', false)";
constexpr char kCreateTable[] = "CREATE TABLE tasks (id text PRIMARY KEY, payload text NOT NULL)";
constexpr char kSeed[] = "INSERT INTO tasks SELECT id::text, repeat('x', 1024) FROM generate_series(1, $1::integer) id";
constexpr char kRead[] = "SELECT payload FROM tasks WHERE id = $1";
constexpr char kWrite[] = "UPDATE tasks SET payload = $2 WHERE id = $1 RETURNING payload";
constexpr char kSlowRead[] = "SELECT payload FROM tasks CROSS JOIN pg_sleep(0.005) WHERE id = $1";
constexpr char kCancelSleep[] = "SELECT pg_sleep(2)";
constexpr char kBegin[] = "BEGIN";
constexpr char kCommit[] = "COMMIT";
constexpr char kRollback[] = "ROLLBACK";
constexpr char kCancelSqlState[] = "57014";
constexpr char kWaiting[] = "SELECT count(*) FROM pg_stat_activity WHERE pid = $1 AND wait_event = 'PgSleep'";
constexpr char kSyncCleanup[] =
    "SELECT count(*) FROM pg_stat_activity WHERE pid = $1 AND state = 'idle' AND xact_start IS NULL";
constexpr char kActiveWaits[] =
    "SELECT coalesce(wait_event_type, 'Running'), count(*) FROM pg_stat_activity "
    "WHERE application_name = $1 AND backend_type = 'client backend' AND state = 'active' GROUP BY 1";
constexpr char kSettings[] =
    "SELECT current_setting('server_version_num'), current_setting('max_connections'), "
    "current_setting('shared_buffers'), current_setting('synchronous_commit'), current_setting('fsync'), "
    "current_setting('track_io_timing'), current_setting('jit')";
constexpr char kSync[] = "sync";
constexpr char kAsync[] = "async";
constexpr char kLookupMode[] = "lookup";
constexpr char kWriteMode[] = "write";
constexpr char kTransactionMode[] = "transaction";
constexpr char kHotTransactionMode[] = "hot_transaction";
constexpr char kSlowMode[] = "slow_lookup";
constexpr char kCancelMode[] = "cancel";
constexpr char kFirstKey[] = "1";
constexpr char kZero[] = "0";
constexpr char kOne[] = "1";
constexpr char kRunning[] = "Running";
constexpr char kIo[] = "IO";
constexpr char kLock[] = "Lock";
constexpr char kClient[] = "Client";
constexpr char kLwLock[] = "LWLock";
constexpr char kTimeout[] = "Timeout";
constexpr std::array kWaitTypes{kRunning, kIo, kLock, kClient, kLwLock, kTimeout};
constexpr auto kOperationBudget = 10s;
constexpr auto kStateBudget = 5s;
constexpr auto kSampleInterval = 10ms;
constexpr auto kControlInterval = 1ms;
constexpr auto kPayloadBytes = 1024;
constexpr double kMillisecondsPerSecond = 1000.0;
constexpr char kUpdatedPayload = 'y';
constexpr auto kMaxRequests = 1'000'000;
constexpr auto kMaxPool = 128;
constexpr auto kMaxConcurrency = 4096;
constexpr auto kSkip = 77;
constexpr auto kOptionCount = 6;
constexpr std::size_t kMedian = 50;
constexpr std::size_t kP95 = 95;
constexpr std::size_t kP99 = 99;
constexpr std::size_t kPercent = 100;

enum class Mode : std::uint8_t { kBlocking, kCoroutine };
enum class Workload : std::uint8_t { kLookup, kWrite, kTransaction, kHotTransaction, kSlowLookup, kCancel };

struct Options {
  Mode mode;
  Workload workload;
  std::size_t requests;
  std::size_t concurrency;
  std::size_t pool;
  std::size_t warmup;
};

std::size_t Number(std::string_view value, std::size_t maximum) {
  std::size_t number{};
  const auto* begin = value.data();
  const auto* end = begin + value.size();
  const auto [parsed, error] = std::from_chars(begin, end, number);
  if (error != std::errc{} || parsed != end || number > maximum) {
    throw std::invalid_argument(kUsage);
  }
  return number;
}

Options Parse(const std::array<std::string_view, kOptionCount>& args) {
  const auto [mode, workload, requests, concurrency, pool, warmup] = args;
  constexpr std::array names{kLookupMode, kWriteMode, kTransactionMode, kHotTransactionMode, kSlowMode, kCancelMode};
  const auto* const match = std::ranges::find(names, workload);
  if ((mode != kSync && mode != kAsync) || match == names.end()) {
    throw std::invalid_argument(kUsage);
  }
  Options options{
      .mode = mode == kSync ? Mode::kBlocking : Mode::kCoroutine,
      .workload = static_cast<Workload>(match - names.begin()),
      .requests = Number(requests, kMaxRequests),
      .concurrency = Number(concurrency, kMaxConcurrency),
      .pool = Number(pool, kMaxPool),
      .warmup = Number(warmup, kMaxRequests),
  };
  if (options.requests == 0 || options.concurrency == 0 || options.pool == 0 ||
      (options.workload == Workload::kCancel &&
       (options.requests != 1 || options.concurrency != 1 || options.pool != 1 || options.warmup != 0))) {
    throw std::invalid_argument(kUsage);
  }
  return options;
}

Connection Connect(const char* dsn) {
  Connection connection(PQconnectdb(dsn), PQfinish);
  if (!connection || PQstatus(connection.get()) != CONNECTION_OK) {
    throw std::runtime_error(kFixtureError);
  }
  return connection;
}

QueryResult Sql(PGconn* connection, const Statement& statement) {
  std::vector<const char*> parameters;
  parameters.reserve(statement.parameters.size());
  for (const auto& value : statement.parameters) {
    parameters.push_back(value.c_str());
  }
  return {PQexecParams(connection, statement.sql.c_str(), static_cast<int>(parameters.size()), nullptr,
                       parameters.data(), nullptr, nullptr, 0),
          PQclear};
}

bool Ok(const QueryResult& result) {
  return result &&
         (PQresultStatus(result.get()) == PGRES_TUPLES_OK || PQresultStatus(result.get()) == PGRES_COMMAND_OK);
}

QueryResult Require(PGconn* connection, const Statement& statement) {
  auto result = Sql(connection, statement);
  if (!Ok(result)) {
    throw std::runtime_error(PQerrorMessage(connection));
  }
  return result;
}

class Fixture {
 public:
  explicit Fixture(const char* dsn)
      : admin(Connect(dsn)),
        schema(kSchemaPrefix + std::to_string(PQbackendPID(admin.get()))),
        drop_((kDropSchema + schema).append(kCascade)) {}

  ~Fixture() {
    if (created_) {
      const QueryResult dropped(PQexec(admin.get(), drop_.c_str()), PQclear);
    }
  }

  Fixture(const Fixture&) = delete;
  Fixture& operator=(const Fixture&) = delete;

  void Seed(std::size_t count) {
    Require(admin.get(), {.sql = kCreateSchema + schema, .parameters = {}});
    created_ = true;
    Require(admin.get(), {.sql = kSearchPath, .parameters = {schema}});
    Require(admin.get(), {.sql = kCreateTable, .parameters = {}});
    Require(admin.get(), {.sql = kSeed, .parameters = {std::to_string(count)}});
  }

  Connection Worker(const char* dsn) const {
    auto worker = Connect(dsn);
    Require(worker.get(), {.sql = kWorkerSettings, .parameters = {schema}});
    return worker;
  }

  Connection admin;
  const std::string schema;

 private:
  const std::string drop_;
  bool created_{false};
};

std::vector<Statement> Statements(Workload workload, std::size_t key) {
  const auto id = workload == Workload::kHotTransaction ? std::string(kFirstKey) : std::to_string(key);
  switch (workload) {
    case Workload::kLookup:
      return {{.sql = kRead, .parameters = {id}}};
    case Workload::kWrite:
      return {{.sql = kWrite, .parameters = {id, std::string(kPayloadBytes, kUpdatedPayload)}}};
    case Workload::kTransaction:
    case Workload::kHotTransaction:
      return {{.sql = kWrite, .parameters = {id, std::string(kPayloadBytes, kUpdatedPayload)}},
              {.sql = kRead, .parameters = {id}}};
    case Workload::kSlowLookup:
      return {{.sql = kSlowRead, .parameters = {id}}};
    case Workload::kCancel:
      return {{.sql = kWrite, .parameters = {id, std::string(kPayloadBytes, kUpdatedPayload)}},
              {.sql = kCancelSleep, .parameters = {}}};
  }
  throw std::logic_error(kUsage);
}

Result Blocking(PGconn* connection, const std::vector<Statement>& statements, bool transaction) {
  if (transaction && !Ok(Sql(connection, {.sql = kBegin, .parameters = {}}))) {
    return {.status = Status::kSqlError};
  }
  QueryResult rows(nullptr, PQclear);
  for (const auto& statement : statements) {
    rows = Sql(connection, statement);
    if (!Ok(rows)) {
      const char* state = rows ? PQresultErrorField(rows.get(), PG_DIAG_SQLSTATE) : nullptr;
      if (transaction && !Ok(Sql(connection, {.sql = kRollback, .parameters = {}}))) {
        return {.status = Status::kConnectionLost};
      }
      return {.status = (state != nullptr) && std::string_view(state) == kCancelSqlState ? Status::kCancelled
                                                                                         : Status::kSqlError};
    }
  }
  if (transaction && !Ok(Sql(connection, {.sql = kCommit, .parameters = {}}))) {
    return {.status = Status::kCommitUnknown};
  }
  return {.status = Status::kOk, .rows = std::move(rows)};
}

bool CheckRow(const Result& result, char expected) {
  return result.status == Status::kOk && result.rows && PQntuples(result.rows.get()) == 1 &&
         PQgetlength(result.rows.get(), 0, 0) == kPayloadBytes && PQgetvalue(result.rows.get(), 0, 0)[0] == expected;
}

struct Operation {
  double latency_ms{};
  double lease_ms{};
};

class Round {
 public:
  Round(std::size_t count, std::size_t concurrency) : admitted_(count), samples_(count), concurrency_(concurrency) {}

  void Start() {
    start_ = Clock::now();
    std::ranges::fill(admitted_ | std::views::take(concurrency_), start_);
  }

  std::optional<std::size_t> Take() {
    const std::lock_guard guard(mutex_);
    if (next_ == samples_.size()) {
      return std::nullopt;
    }
    ++active_;
    peak_ = std::max(peak_, active_);
    return next_++;
  }

  void Done(std::size_t index, Clock::time_point lease, bool ok) {
    const std::lock_guard guard(mutex_);
    const auto now = Clock::now();
    samples_[index] = {.latency_ms = Milliseconds(now - admitted_[index]).count(),
                       .lease_ms = Milliseconds(now - lease).count()};
    errors_ += ok ? 0U : 1U;
    --active_;
    const auto admitted = completed_++ + concurrency_;
    if (admitted < samples_.size()) {
      admitted_[admitted] = now;
    }
    end_ = now;
  }

  void Print(double cpu_seconds, std::size_t pool, std::size_t workers) const {
    const double seconds = std::chrono::duration<double>(end_ - start_).count();
    std::vector<double> latency;
    std::vector<double> queue;
    latency.reserve(samples_.size());
    queue.reserve(samples_.size());
    double lease_ms = 0;
    for (const auto& sample : samples_) {
      latency.push_back(sample.latency_ms);
      queue.push_back(sample.latency_ms - sample.lease_ms);
      lease_ms += sample.lease_ms;
    }
    std::ranges::sort(latency);
    std::ranges::sort(queue);
    std::cout << "seconds=" << seconds << '\n'
              << "ops_per_second=" << static_cast<double>(samples_.size()) / seconds << '\n'
              << "p50_ms=" << Percentile(latency, kMedian) << '\n'
              << "p95_ms=" << Percentile(latency, kP95) << '\n'
              << "p99_ms=" << Percentile(latency, kP99) << '\n'
              << "max_ms=" << latency.back() << '\n'
              << "queue_p99_ms=" << Percentile(queue, kP99) << '\n'
              << "cpu_seconds=" << cpu_seconds << '\n'
              << "worker_threads=" << workers << '\n'
              << "peak_leases=" << peak_ << '\n'
              << "pool_utilization=" << lease_ms / (seconds * kMillisecondsPerSecond * static_cast<double>(pool))
              << '\n'
              << "errors=" << errors_ << '\n';
  }

  [[nodiscard]] std::size_t Errors() const { return errors_; }

 private:
  static double Percentile(const std::vector<double>& sorted, std::size_t percent) {
    return sorted[((sorted.size() * percent + kPercent - 1) / kPercent) - 1];
  }

  std::mutex mutex_;
  std::vector<Clock::time_point> admitted_;
  std::vector<Operation> samples_;
  const std::size_t concurrency_;
  Clock::time_point start_;
  Clock::time_point end_;
  std::size_t next_{};
  std::size_t completed_{};
  std::size_t active_{};
  std::size_t peak_{};
  std::size_t errors_{};
};

constexpr char kCancelBackend[] = "SELECT pg_cancel_backend($1)";
constexpr char kDisconnected[] = "SELECT count(*) FROM pg_stat_activity WHERE pid = $1";
constexpr char kTrue[] = "t";
constexpr char kOriginalPayload = 'x';
class WaitSamples {
 public:
  void Observe(PGconn* observer, const std::string& schema, std::stop_token stop) {
    while (!stop.stop_requested()) {
      const auto result = Sql(observer, {.sql = kActiveWaits, .parameters = {schema}});
      if (!Ok(result)) {
        ++errors_;
        return;
      }
      ++samples_;
      for (int row = 0; row < PQntuples(result.get()); ++row) {
        const std::string_view event(PQgetvalue(result.get(), row, 0));
        const auto* const match = std::ranges::find(kWaitTypes, event);
        const auto index = static_cast<std::size_t>(match - kWaitTypes.begin());
        counts_.at(index) += Number(PQgetvalue(result.get(), row, 1), kMaxPool);
      }
      std::this_thread::sleep_for(kSampleInterval);
    }
  }

  void Print() const {
    constexpr std::array<std::string_view, kWaitTypes.size() + 1> keys{
        "running_observations", "io_waits",      "lock_waits", "client_waits",
        "lwlock_waits",         "timeout_waits", "other_waits"};
    std::cout << "wait_samples=" << samples_ << '\n' << "sampler_errors=" << errors_ << '\n';
    for (std::size_t index = 0; index < keys.size(); ++index) {
      std::cout << keys[index] << '=' << counts_[index] << '\n';
    }
  }

  [[nodiscard]] std::size_t Errors() const { return errors_; }

 private:
  std::array<std::size_t, kWaitTypes.size() + 1> counts_{};
  std::size_t samples_{};
  std::size_t errors_{};
};

bool IsTransaction(Workload workload) {
  return workload == Workload::kTransaction || workload == Workload::kHotTransaction || workload == Workload::kCancel;
}

char ExpectedPayload(Workload workload) {
  return workload == Workload::kWrite || IsTransaction(workload) ? kUpdatedPayload : kOriginalPayload;
}

asio::awaitable<void> AsyncWorker(Session& session, Round& round, Workload workload, std::size_t offset) {
  while (const auto index = round.Take()) {
    const auto start = Clock::now();
    auto statements = Statements(workload, offset + *index);
    const Request request{.deadline = start + kOperationBudget, .stop = {}};
    Result result{.status = Status::kClosed};
    if (IsTransaction(workload)) {
      result = co_await session.Transaction(std::move(statements), request);
    } else {
      result = co_await session.Lookup(std::move(statements.front()), request);
    }
    round.Done(*index, start, CheckRow(result, ExpectedPayload(workload)));
  }
}

void BlockingWorker(PGconn* connection, Round& round, Workload workload, std::size_t offset) {
  while (const auto index = round.Take()) {
    const auto start = Clock::now();
    const auto result = Blocking(connection, Statements(workload, offset + *index), IsTransaction(workload));
    round.Done(*index, start, CheckRow(result, ExpectedPayload(workload)));
  }
}

double CpuSeconds(std::clock_t start) {
  return static_cast<double>(std::clock() - start) / static_cast<double>(CLOCKS_PER_SEC);
}

class Workers {
 public:
  Workers(const Fixture& fixture, const char* dsn, const Options& options)
      : mode_(options.mode), workload_(options.workload) {
    const auto size = std::min(options.pool, options.concurrency);
    for (std::size_t index = 0; index < options.pool; ++index) {
      auto connection = fixture.Worker(dsn);
      if (mode_ == Mode::kCoroutine && index < size) {
        sessions_.push_back(std::make_unique<Session>(io_.get_executor(), std::move(connection)));
      } else {
        connections_.push_back(std::move(connection));
      }
    }
    active_slots_ = size;
  }

  [[nodiscard]] std::size_t ThreadCount() const { return mode_ == Mode::kCoroutine ? 1 : active_slots_; }

  double Run(Round& round, std::size_t offset) {
    return mode_ == Mode::kCoroutine ? RunAsync(round, offset) : RunBlocking(round, offset);
  }

 private:
  double RunAsync(Round& round, std::size_t offset) {
    io_.restart();
    std::vector<std::future<void>> results;
    results.reserve(sessions_.size());
    for (const auto& session : sessions_) {
      results.push_back(asio::co_spawn(io_, AsyncWorker(*session, round, workload_, offset), asio::use_future));
    }
    round.Start();
    const auto cpu = std::clock();
    io_.run();
    const double seconds = CpuSeconds(cpu);
    for (auto& result : results) {
      result.get();
    }
    return seconds;
  }

  double RunBlocking(Round& round, std::size_t offset) {
    std::latch ready(static_cast<std::ptrdiff_t>(active_slots_));
    std::vector<std::future<void>> results;
    std::vector<std::jthread> threads;
    std::promise<void> start;
    const auto gate = start.get_future().share();
    results.reserve(active_slots_);
    threads.reserve(active_slots_);
    for (std::size_t index = 0; index < active_slots_; ++index) {
      std::packaged_task<void()> worker([&, gate, connection = connections_[index].get()] {
        ready.count_down();
        gate.get();
        BlockingWorker(connection, round, workload_, offset);
      });
      results.push_back(worker.get_future());
      threads.emplace_back(std::move(worker));
    }
    ready.wait();
    round.Start();
    const auto cpu = std::clock();
    start.set_value();
    for (auto& result : results) {
      result.get();
    }
    return CpuSeconds(cpu);
  }

  const Mode mode_;
  const Workload workload_;
  asio::io_context io_;
  std::size_t active_slots_{};
  std::vector<Connection> connections_;
  std::vector<std::unique_ptr<Session>> sessions_;
};

void PrintSettings(PGconn* connection) {
  constexpr std::array<std::string_view, 7> keys{
      "postgres_version", "max_connections", "shared_buffers", "synchronous_commit", "fsync", "track_io_timing", "jit"};
  const auto settings = Require(connection, {.sql = kSettings, .parameters = {}});
  for (std::size_t index = 0; index < keys.size(); ++index) {
    std::cout << keys[index] << '=' << PQgetvalue(settings.get(), 0, static_cast<int>(index)) << '\n';
  }
  std::cout << "libpq_version=" << PQlibVersion() << '\n';
}

bool Compare(const Fixture& fixture, const char* dsn, const Options& options) {
  Workers workers(fixture, dsn, options);
  if (options.warmup > 0) {
    Round warmup(options.warmup, options.concurrency);
    workers.Run(warmup, 1);
    if (warmup.Errors() != 0) {
      throw std::runtime_error(kFixtureError);
    }
  }
  Round timed(options.requests, options.concurrency);
  WaitSamples waits;
  auto observer = Connect(dsn);
  std::jthread sampler([&](std::stop_token stop) { waits.Observe(observer.get(), fixture.schema, stop); });
  const double cpu = workers.Run(timed, options.warmup + 1);
  sampler.request_stop();
  sampler.join();
  timed.Print(cpu, options.pool, workers.ThreadCount());
  waits.Print();
  return timed.Errors() == 0 && waits.Errors() == 0;
}

void WaitState(PGconn* control, const Statement& query, std::string_view expected) {
  const auto deadline = Clock::now() + kStateBudget;
  do {
    const auto result = Require(control, query);
    if (PQgetvalue(result.get(), 0, 0) == expected) {
      return;
    }
    std::this_thread::sleep_for(kControlInterval);
  } while (Clock::now() < deadline);
  throw std::runtime_error(kCancelError);
}

struct Completion {
  Clock::time_point at;
  Status status;
};

Completion CancelWork(Mode mode, Connection& connection, const std::stop_token& stop) {
  const auto statements = Statements(Workload::kCancel, 1);
  if (mode == Mode::kBlocking) {
    const auto result = Blocking(connection.get(), statements, true);
    return {.at = Clock::now(), .status = result.status};
  }
  asio::io_context io;
  Session session(io.get_executor(), std::move(connection));
  const Request request{.deadline = Clock::now() + kOperationBudget, .stop = stop};
  auto result = asio::co_spawn(io, session.Transaction(statements, request), asio::use_future);
  io.run();
  return {.at = Clock::now(), .status = result.get().status};
}

bool Cancel(const Fixture& fixture, const char* dsn, Mode mode) {
  auto connection = fixture.Worker(dsn);
  const auto pid = std::to_string(PQbackendPID(connection.get()));
  std::stop_source stop;
  std::packaged_task<Completion()> operation([&] { return CancelWork(mode, connection, stop.get_token()); });
  auto result = operation.get_future();
  std::jthread worker(std::move(operation));
  WaitState(fixture.admin.get(), {.sql = kWaiting, .parameters = {pid}}, kOne);
  const auto requested = Clock::now();
  if (mode == Mode::kCoroutine) {
    stop.request_stop();
  } else {
    const auto cancel = Require(fixture.admin.get(), {.sql = kCancelBackend, .parameters = {pid}});
    if (std::string_view(PQgetvalue(cancel.get(), 0, 0)) != kTrue) {
      throw std::runtime_error(kCancelError);
    }
  }
  const auto completed = result.get();
  if (mode == Mode::kCoroutine) {
    WaitState(fixture.admin.get(), {.sql = kDisconnected, .parameters = {pid}}, kZero);
  } else {
    WaitState(fixture.admin.get(), {.sql = kSyncCleanup, .parameters = {pid}}, kOne);
  }
  const auto cleaned = Clock::now();
  const auto rows = Require(fixture.admin.get(), {.sql = kRead, .parameters = {kFirstKey}});
  const bool rolled_back = PQntuples(rows.get()) == 1 && PQgetvalue(rows.get(), 0, 0)[0] == kOriginalPayload;
  const bool ok = completed.status == Status::kCancelled && rolled_back && completed.at >= requested;
  std::cout << "cancel_caller_ms=" << Milliseconds(completed.at - requested).count() << '\n'
            << "cancel_backend_ms=" << Milliseconds(cleaned - requested).count() << '\n'
            << "errors=" << (ok ? 0 : 1) << '\n';
  return ok;
}

}  // namespace
}  // namespace a2a::test::postgres_async

int main(int argc, char* argv[]) {
  using namespace a2a::test::postgres_async;
  try {
    if (argc != kOptionCount + 1) {
      throw std::invalid_argument(kUsage);
    }
    std::array<std::string_view, kOptionCount> args;
    std::copy_n(argv + 1, kOptionCount, args.begin());
    const auto options = Parse(args);
    const char* dsn = std::getenv(kDsnEnv);
    if (dsn == nullptr || *dsn == '\0') {
      std::cerr << kDsnEnv << '\n';
      return kSkip;
    }
    Fixture fixture(dsn);
    fixture.Seed(options.requests + options.warmup);
    PrintSettings(fixture.admin.get());
    const bool ok =
        options.workload == Workload::kCancel ? Cancel(fixture, dsn, options.mode) : Compare(fixture, dsn, options);
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return EXIT_FAILURE;
  }
}
