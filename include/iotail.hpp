#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace iotail {

// Small deterministic generator so a seed gives the same run on every platform.
struct Rng {
  uint64_t s;
  explicit Rng(uint64_t seed) : s(seed) {}
  uint64_t next() {
    uint64_t z = (s += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
  }
  double uni() { return (next() >> 11) * (1.0 / 9007199254740992.0); }
};

// One completed I/O. Stage columns are negative when not measured (real bench).
struct TraceRow {
  double t_us = 0;        // when the application asked for the I/O
  double lat_us = 0;      // ask to completion
  double host_us = -1;    // ask to the doorbell (submission path)
  double devq_us = -1;    // doorbell to the device starting it
  double service_us = -1; // device start to completion
};

struct Summary {
  double iops = 0, mb_s = 0, mean_us = 0, p50 = 0, p90 = 0, p99 = 0, p999 = 0, max = 0;
};

Summary summarize(const std::vector<double>& lat_us, double duration_us, uint32_t block);

// ---- Simulator: closed loop, `qd` I/Os always outstanding -----------------
struct SimConfig {
  int qd = 32;
  int channels = 16;           // parallel units inside the device
  int batch = 1;               // I/Os per doorbell
  uint64_t ops = 20000;
  uint32_t block = 4096;
  double base_us = 80;         // fixed device time per I/O
  double mb_per_s = 400;       // per-channel transfer rate
  double jitter = 0.2;         // +/- fraction applied to service time
  double submit_us = 8;        // host cost per doorbell (syscall, MMIO, interrupt)
  double per_op_us = 0.3;      // host cost per I/O in a doorbell
  double gc_period_us = 0;     // 0 = no stalls
  double gc_stall_us = 0;      // whole device pauses this long every period
  uint64_t seed = 1;
};

std::vector<TraceRow> simulate(const SimConfig& c, double* duration_us = nullptr);

// ---- Real I/O benchmark (pread/pwrite, one thread per queue slot) ---------
struct BenchConfig {
  std::string path = "iotail.dat";
  uint64_t size_mb = 64;
  uint32_t block = 4096;
  int qd = 4;
  uint64_t ops = 20000;
  std::string rw = "read";      // read | write | mix (70% read)
  std::string pattern = "rand"; // rand | seq
  bool direct = false;          // bypass the page cache
  uint64_t seed = 1;
};

std::vector<TraceRow> run_bench(const BenchConfig& c, double* duration_us);

// ---- Root cause analysis over a trace -------------------------------------
struct Rca {
  size_t n = 0;
  Summary s;
  size_t slow_ops = 0;       // latency above 2x the median
  size_t events = 0;         // clusters of slow ops in time
  double period_us = 0;      // median gap between events
  double period_cv = 0;      // spread of those gaps
  bool periodic = false;
  bool has_stages = false;
  double host_pct = 0, devq_pct = 0, service_pct = 0;  // share of tail excess
  std::string verdict;
};

Rca analyze(const std::vector<TraceRow>& rows, uint32_t block, double duration_us);

std::vector<TraceRow> read_csv(const std::string& path);
void write_csv(const std::string& path, const std::vector<TraceRow>& rows);
std::vector<int> histogram(const std::vector<TraceRow>& rows);  // half-octave buckets from 1 us

}  // namespace iotail
