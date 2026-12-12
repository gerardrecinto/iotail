#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>

#include "iotail.hpp"

using namespace iotail;

static const char* USAGE =
    "usage:\n"
    "  iotail bench [--file P] [--size-mb N] [--block B] [--qd N] [--ops N] [--rw read|write|mix]\n"
    "               [--pattern rand|seq] [--direct] [--trace out.csv] [--rca]\n"
    "  iotail sim   [--qd N] [--channels N] [--batch N] [--ops N] [--block B] [--base-us X] [--mb-per-s X]\n"
    "               [--submit-us X] [--gc-period-us X --gc-stall-us X] [--seed N] [--trace out.csv] [--rca]\n"
    "  iotail rca trace.csv [--block B]\n"
    "  iotail sweep\n";

typedef std::map<std::string, std::string> Args;

static Args parse(int argc, char** argv, int from, const char* const* flags) {
  Args a;
  for (int i = from; i < argc; i++) {
    std::string k = argv[i];
    if (k.rfind("--", 0) != 0) { a["_"] = k; continue; }
    k = k.substr(2);
    bool is_flag = false;
    for (const char* const* f = flags; *f; f++) if (k == *f) is_flag = true;
    if (is_flag) { a[k] = "1"; continue; }
    if (i + 1 >= argc) throw std::runtime_error("--" + k + " needs a value");
    a[k] = argv[++i];
  }
  return a;
}
static double num(const Args& a, const char* k, double d) {
  auto it = a.find(k);
  if (it == a.end()) return d;
  char* end = nullptr;
  double v = std::strtod(it->second.c_str(), &end);
  if (end == it->second.c_str() || *end) throw std::runtime_error(std::string("--") + k + " needs a number, got " + it->second);
  return v;
}
static std::string str(const Args& a, const char* k, const std::string& d) {
  auto it = a.find(k);
  return it == a.end() ? d : it->second;
}

static std::string rca_json(const Rca& r) {
  char b[700];
  std::snprintf(b, sizeof b,
      "{\"n\":%zu,\"slow_ops\":%zu,\"events\":%zu,\"periodic\":%s,\"period_us\":%.1f,\"period_cv\":%.3f,"
      "\"stages\":%s,\"host_pct\":%.1f,\"devq_pct\":%.1f,\"service_pct\":%.1f,\"verdict\":\"%s\"}",
      r.n, r.slow_ops, r.events, r.periodic ? "true" : "false", r.period_us, r.period_cv,
      r.has_stages ? "true" : "false", r.host_pct, r.devq_pct, r.service_pct, r.verdict.c_str());
  return b;
}

static std::string sum_json(const Summary& s) {
  char b[300];
  std::snprintf(b, sizeof b, "\"iops\":%.0f,\"mb_s\":%.1f,\"mean_us\":%.1f,\"p50_us\":%.1f,\"p90_us\":%.1f,\"p99_us\":%.1f,\"p999_us\":%.1f,\"max_us\":%.1f",
                s.iops, s.mb_s, s.mean_us, s.p50, s.p90, s.p99, s.p999, s.max);
  return b;
}

static void report(const char* mode, const std::string& head, const std::vector<TraceRow>& rows, double dur,
                   uint32_t block, const Args& a) {
  std::vector<double> lat;
  for (auto& r : rows) lat.push_back(r.lat_us);
  Summary s = summarize(lat, dur, block);
  std::string out = std::string("{\"mode\":\"") + mode + "\"," + head + "," + sum_json(s);
  if (a.count("rca")) out += ",\"rca\":" + rca_json(analyze(rows, block, dur));
  out += "}";
  std::puts(out.c_str());
  if (a.count("trace")) write_csv(a.at("trace"), rows);
}

static SimConfig sim_cfg(const Args& a) {
  SimConfig c;
  c.qd = (int)num(a, "qd", c.qd);
  c.channels = (int)num(a, "channels", c.channels);
  c.batch = (int)num(a, "batch", c.batch);
  c.ops = (uint64_t)num(a, "ops", (double)c.ops);
  c.block = (uint32_t)num(a, "block", c.block);
  c.base_us = num(a, "base-us", c.base_us);
  c.mb_per_s = num(a, "mb-per-s", c.mb_per_s);
  c.jitter = num(a, "jitter", c.jitter);
  c.submit_us = num(a, "submit-us", c.submit_us);
  c.gc_period_us = num(a, "gc-period-us", 0);
  c.gc_stall_us = num(a, "gc-stall-us", 0);
  c.seed = (uint64_t)num(a, "seed", 1);
  return c;
}

static std::string run_json(const SimConfig& c, bool gc, const std::vector<TraceRow>& rows, double dur) {
  std::vector<double> lat;
  for (auto& r : rows) lat.push_back(r.lat_us);
  Summary s = summarize(lat, dur, c.block);
  char b[400];
  std::snprintf(b, sizeof b, "{\"gc\":%d,\"block\":%u,\"batch\":%d,\"qd\":%d,\"iops\":%.0f,\"mb_s\":%.1f,\"p50\":%.1f,\"p99\":%.1f,\"p999\":%.1f}",
                gc ? 1 : 0, c.block, c.batch, c.qd, s.iops, s.mb_s, s.p50, s.p99, s.p999);
  return b;
}

static std::string tail_json(const SimConfig& c) {
  double dur = 0;
  auto rows = simulate(c, &dur);
  std::vector<double> lat;
  for (auto& r : rows) lat.push_back(r.lat_us);
  Summary s = summarize(lat, dur, c.block);
  std::ostringstream o;
  o << "{\"p50\":" << s.p50 << ",\"p99\":" << s.p99 << ",\"p999\":" << s.p999 << ",\"max\":" << s.max << ",\"hist\":[";
  auto h = histogram(rows);
  for (size_t i = 0; i < h.size(); i++) o << (i ? "," : "") << h[i];
  o << "],\"rca\":" << rca_json(analyze(rows, c.block, dur)) << "}";
  return o.str();
}

static int sweep() {
  const int qds[] = {1, 2, 4, 8, 16, 32, 64, 128, 256};
  const uint32_t blocks[] = {4096, 16384, 65536, 262144};
  const int batches[] = {1, 8, 32};
  std::string out = "{\"runs\":[";
  bool first = true;
  for (int gc = 0; gc < 2; gc++)
    for (uint32_t bs : blocks)
      for (int b : batches)
        for (int qd : qds) {
          SimConfig c;
          c.qd = qd; c.block = bs; c.batch = b;
          if (gc) { c.gc_period_us = 10000; c.gc_stall_us = 1500; }
          double dur = 0;
          auto rows = simulate(c, &dur);
          out += (first ? "" : ",") + run_json(c, gc, rows, dur);
          first = false;
        }
  SimConfig t;
  t.qd = 32; t.batch = 8; t.ops = 60000;
  out += "],\"tail\":{\"off\":" + tail_json(t);
  t.gc_period_us = 10000; t.gc_stall_us = 1500;
  out += ",\"on\":" + tail_json(t) + "}}";
  std::puts(out.c_str());
  return 0;
}

int main(int argc, char** argv) {
  try {
    if (argc < 2) { std::fputs(USAGE, stderr); return 2; }
    std::string cmd = argv[1];
    static const char* const flags[] = {"direct", "rca", nullptr};
    if (cmd == "sweep") return sweep();
    Args a = parse(argc, argv, 2, flags);
    if (cmd == "sim") {
      SimConfig c = sim_cfg(a);
      double dur = 0;
      auto rows = simulate(c, &dur);
      char head[300];
      std::snprintf(head, sizeof head, "\"qd\":%d,\"channels\":%d,\"batch\":%d,\"block\":%u,\"ops\":%llu", c.qd, c.channels, c.batch, c.block, (unsigned long long)c.ops);
      report("sim", head, rows, dur, c.block, a);
      return 0;
    }
    if (cmd == "bench") {
      BenchConfig c;
      c.path = str(a, "file", c.path);
      c.size_mb = (uint64_t)num(a, "size-mb", (double)c.size_mb);
      c.block = (uint32_t)num(a, "block", c.block);
      c.qd = (int)num(a, "qd", c.qd);
      c.ops = (uint64_t)num(a, "ops", (double)c.ops);
      c.rw = str(a, "rw", c.rw);
      c.pattern = str(a, "pattern", c.pattern);
      c.direct = a.count("direct") > 0;
      c.seed = (uint64_t)num(a, "seed", 1);
      double dur = 0;
      auto rows = run_bench(c, &dur);
      char head[600];
      std::snprintf(head, sizeof head, "\"file\":\"%s\",\"block\":%u,\"qd\":%d,\"ops\":%llu,\"rw\":\"%s\",\"pattern\":\"%s\",\"direct\":%s",
                    c.path.c_str(), c.block, c.qd, (unsigned long long)c.ops, c.rw.c_str(), c.pattern.c_str(), c.direct ? "true" : "false");
      report("bench", head, rows, dur, c.block, a);
      return 0;
    }
    if (cmd == "rca") {
      if (!a.count("_")) throw std::runtime_error("rca needs a trace file");
      auto rows = read_csv(a.at("_"));
      double dur = 0;
      for (auto& r : rows) dur = std::max(dur, r.t_us + r.lat_us);
      uint32_t block = (uint32_t)num(a, "block", 4096);
      Rca r = analyze(rows, block, dur);
      std::vector<double> lat;
      std::string out = "{\"mode\":\"rca\"," + sum_json(r.s) + ",\"rca\":" + rca_json(r) + "}";
      std::puts(out.c_str());
      return 0;
    }
    std::fputs(USAGE, stderr);
    return 2;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
}
