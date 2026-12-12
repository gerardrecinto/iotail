#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "iotail.hpp"

using namespace iotail;

static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

struct Run { Summary s; Rca r; std::vector<TraceRow> rows; double dur; };
static Run go(SimConfig c) {
  Run x;
  x.rows = simulate(c, &x.dur);
  std::vector<double> lat;
  for (auto& r : x.rows) lat.push_back(r.lat_us);
  x.s = summarize(lat, x.dur, c.block);
  x.r = analyze(x.rows, c.block, x.dur);
  return x;
}

int main() {
  // Nearest-rank percentiles.
  std::vector<double> v;
  for (int i = 1; i <= 100; i++) v.push_back(i);
  Summary s = summarize(v, 1e6, 4096);
  CHECK(s.p50 == 50 && s.p90 == 90 && s.p99 == 99 && s.max == 100);

  // Same seed, same run.
  SimConfig base;
  auto a = go(base), b = go(base);
  bool same = a.rows.size() == b.rows.size();
  for (size_t i = 0; same && i < a.rows.size(); i++) same = a.rows[i].lat_us == b.rows[i].lat_us;
  CHECK(same);

  // Closed loop: IOPS times mean latency is the queue depth, with and without stalls.
  const int qds[] = {1, 4, 32, 128};
  const int bats[] = {1, 8};
  for (int qd : qds) for (int bt : bats) for (int gc = 0; gc < 2; gc++) {
    SimConfig c; c.qd = qd; c.batch = bt;
    if (gc) { c.gc_period_us = 10000; c.gc_stall_us = 1500; }
    auto r = go(c);
    double L = r.s.iops * r.s.mean_us / 1e6;
    CHECK(std::fabs(L - qd) / qd < 0.02);
  }

  // One I/O at a time, no jitter: latency is exactly the sum of its parts.
  {
    SimConfig c; c.qd = 1; c.jitter = 0; c.ops = 100;
    auto r = go(c);
    double want = c.submit_us + c.per_op_us + c.base_us + c.block / c.mb_per_s;
    CHECK(std::fabs(r.s.p50 - want) < 1e-6 && std::fabs(r.s.max - want) < 1e-6);
  }

  // Deep queue, big doorbells: the device is the limit, channels / service time.
  {
    SimConfig c; c.qd = 256; c.batch = 32; c.jitter = 0; c.ops = 50000;
    auto r = go(c);
    double cap = c.channels * 1e6 / (c.base_us + c.block / c.mb_per_s);
    CHECK(std::fabs(r.s.iops - cap) / cap < 0.03);
  }

  // Doorbell batching helps when the host is the limit.
  {
    SimConfig c; c.qd = 64; c.batch = 1;
    auto r1 = go(c);
    c.batch = 8;
    auto r8 = go(c);
    CHECK(r8.s.iops > 1.3 * r1.s.iops);
  }

  // A periodic device stall wrecks p99.9 and the analyzer finds the period.
  {
    SimConfig c; c.qd = 32; c.batch = 8; c.ops = 60000;
    auto off = go(c);
    c.gc_period_us = 10000; c.gc_stall_us = 1500;
    auto on = go(c);
    CHECK(on.s.p999 > 3 * off.s.p999);
    CHECK(on.r.periodic);
    CHECK(std::fabs(on.r.period_us - 10000) / 10000 < 0.10);
    CHECK(!off.r.periodic);
    CHECK(off.r.slow_ops == 0 && off.r.verdict.find("no slow ops") == 0);
    CHECK(on.r.has_stages && on.r.devq_pct + on.r.service_pct > 90);
  }

  // Bad input is refused with a message.
  { SimConfig c; c.gc_period_us = 100; c.gc_stall_us = 200; bool t = false; try { simulate(c); } catch (const std::exception&) { t = true; } CHECK(t); }
  { SimConfig c; c.qd = 0; bool t = false; try { simulate(c); } catch (const std::exception&) { t = true; } CHECK(t); }

  // Trace round trip through csv.
  {
    SimConfig c; c.ops = 500;
    auto rows = simulate(c);
    write_csv("test_trace.csv", rows);
    auto back = read_csv("test_trace.csv");
    CHECK(back.size() == rows.size() && back[7].devq_us >= 0 && std::fabs(back[7].lat_us - rows[7].lat_us) < 0.01);
    std::remove("test_trace.csv");
  }

  // Real I/O on a temporary file.
  {
    BenchConfig c; c.path = "test_bench.dat"; c.size_mb = 2; c.qd = 3; c.ops = 301; c.rw = "mix";
    double dur = 0;
    auto rows = run_bench(c, &dur);
    CHECK(rows.size() == 301 && dur > 0);
    bool pos = true;
    for (auto& r : rows) if (r.lat_us <= 0) pos = false;
    CHECK(pos);
    c.rw = "bogus";
    bool t = false; try { run_bench(c, &dur); } catch (const std::exception&) { t = true; }
    CHECK(t);
    std::remove("test_bench.dat");
  }

  if (fails) { std::printf("%d checks failed\n", fails); return 1; }
  std::printf("all tests passed\n");
  return 0;
}
