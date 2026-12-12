#include "iotail.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <queue>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <chrono>

#include <fcntl.h>
#include <unistd.h>

namespace iotail {

static double pct(const std::vector<double>& sorted, double p) {
  if (sorted.empty()) return 0;
  size_t k = (size_t)std::ceil(p * sorted.size());
  if (k < 1) k = 1;
  if (k > sorted.size()) k = sorted.size();
  return sorted[k - 1];
}

Summary summarize(const std::vector<double>& lat, double duration_us, uint32_t block) {
  Summary s;
  if (lat.empty()) return s;
  std::vector<double> v(lat);
  std::sort(v.begin(), v.end());
  double sum = 0;
  for (double x : v) sum += x;
  s.mean_us = sum / v.size();
  s.p50 = pct(v, 0.50);
  s.p90 = pct(v, 0.90);
  s.p99 = pct(v, 0.99);
  s.p999 = pct(v, 0.999);
  s.max = v.back();
  if (duration_us > 0) {
    s.iops = v.size() * 1e6 / duration_us;
    s.mb_s = s.iops * block / 1e6;
  }
  return s;
}

// ---- simulator -------------------------------------------------------------

static void check(const SimConfig& c) {
  if (c.qd < 1) throw std::runtime_error("qd must be at least 1");
  if (c.channels < 1) throw std::runtime_error("channels must be at least 1");
  if (c.batch < 1) throw std::runtime_error("batch must be at least 1");
  if (c.ops < 1) throw std::runtime_error("ops must be at least 1");
  if (c.block == 0 || c.mb_per_s <= 0) throw std::runtime_error("block and mb-per-s must be positive");
  if (c.jitter < 0 || c.jitter >= 1) throw std::runtime_error("jitter must be in [0, 1)");
  if (c.gc_period_us < 0 || c.gc_stall_us < 0) throw std::runtime_error("gc values cannot be negative");
  if (c.gc_period_us > 0 && c.gc_stall_us >= c.gc_period_us)
    throw std::runtime_error("gc stall must be shorter than the gc period");
}

// Stalls are windows [k*P, k*P + S) for k >= 1.
static double skip_stall(double t, double P, double S) {
  if (P <= 0 || t < P) return t;
  double k = std::floor(t / P);
  return t < k * P + S ? k * P + S : t;
}

static double advance(double t, double rem, double P, double S) {
  if (P <= 0) return t + rem;
  for (;;) {
    double ns = (std::floor(t / P) + 1) * P;
    if (t + rem <= ns) return t + rem;
    rem -= ns - t;
    t = ns + S;
  }
}

std::vector<TraceRow> simulate(const SimConfig& c, double* duration_us) {
  check(c);
  Rng rng(c.seed);
  std::priority_queue<double, std::vector<double>, std::greater<double>> slots;
  for (int i = 0; i < c.qd; i++) slots.push(0.0);
  std::vector<double> chan(c.channels, 0.0);
  std::vector<TraceRow> out;
  out.reserve(c.ops);
  double host_free = 0, last = 0;
  uint64_t issued = 0;
  double xfer = c.block / c.mb_per_s;  // microseconds
  while (issued < c.ops) {
    double now = std::max(host_free, slots.top());
    std::vector<double> req;
    while (!slots.empty() && slots.top() <= now && (int)req.size() < c.batch && issued + req.size() < c.ops) {
      req.push_back(slots.top());
      slots.pop();
    }
    double issue = now + c.submit_us + req.size() * c.per_op_us;
    host_free = issue;
    for (double r : req) {
      auto it = std::min_element(chan.begin(), chan.end());
      double start = skip_stall(std::max(issue, *it), c.gc_period_us, c.gc_stall_us);
      double service = (c.base_us + xfer) * (1 + c.jitter * (rng.uni() * 2 - 1));
      double fin = advance(start, service, c.gc_period_us, c.gc_stall_us);
      *it = fin;
      slots.push(fin);
      last = std::max(last, fin);
      TraceRow t;
      t.t_us = r;
      t.lat_us = fin - r;
      t.host_us = issue - r;
      t.devq_us = start - issue;
      t.service_us = fin - start;
      out.push_back(t);
    }
    issued += req.size();
  }
  if (duration_us) *duration_us = last;
  return out;
}

// ---- real bench ------------------------------------------------------------

static double now_us() {
  using namespace std::chrono;
  return duration_cast<duration<double, std::micro>>(steady_clock::now().time_since_epoch()).count();
}

std::vector<TraceRow> run_bench(const BenchConfig& c, double* duration_us) {
  if (c.block < 512 || c.block % 512) throw std::runtime_error("block must be a multiple of 512");
  if (c.qd < 1 || c.ops < 1) throw std::runtime_error("qd and ops must be at least 1");
  if (c.rw != "read" && c.rw != "write" && c.rw != "mix") throw std::runtime_error("rw must be read, write or mix");
  if (c.pattern != "rand" && c.pattern != "seq") throw std::runtime_error("pattern must be rand or seq");
  uint64_t bytes = c.size_mb * 1024 * 1024;
  uint64_t blocks = bytes / c.block;
  if (blocks < (uint64_t)c.qd) throw std::runtime_error("file is too small for this block size and qd");

  int flags = O_RDWR | O_CREAT;
#ifdef O_DIRECT
  if (c.direct) flags |= O_DIRECT;
#endif
  int fd = ::open(c.path.c_str(), flags, 0644);
  if (fd < 0) {
    if (c.direct) throw std::runtime_error("cannot open " + c.path + " with direct I/O here; rerun without --direct");
    throw std::runtime_error("cannot open " + c.path);
  }
#if defined(F_NOCACHE)
  if (c.direct) fcntl(fd, F_NOCACHE, 1);
#endif
  auto close_fd = [&] { ::close(fd); };

  // Fill the file so reads return real data, not holes.
  off_t have = lseek(fd, 0, SEEK_END);
  if ((uint64_t)have < bytes) {
    void* fill = nullptr;
    if (posix_memalign(&fill, 4096, 1 << 20)) { close_fd(); throw std::runtime_error("out of memory"); }
    Rng r(c.seed);
    for (size_t i = 0; i < (1 << 20); i += 8) *(uint64_t*)((char*)fill + i) = r.next();
    for (uint64_t off = have; off < bytes; off += (1 << 20)) {
      uint64_t len = std::min<uint64_t>(1 << 20, bytes - off);
      if (pwrite(fd, fill, len, off) != (ssize_t)len) { free(fill); close_fd(); throw std::runtime_error("cannot fill " + c.path); }
    }
    free(fill);
    fsync(fd);
  }

  std::vector<std::vector<TraceRow>> per(c.qd);
  std::vector<std::string> errs(c.qd);
  std::vector<std::thread> th;
  double t0 = now_us();
  for (int w = 0; w < c.qd; w++) {
    uint64_t n = c.ops / c.qd + ((uint64_t)w < c.ops % c.qd ? 1 : 0);
    th.emplace_back([&, w, n] {
      void* buf = nullptr;
      if (posix_memalign(&buf, 4096, c.block)) { errs[w] = "out of memory"; return; }
      Rng rng(c.seed * 1000003ULL + w);
      for (size_t i = 0; i < c.block; i += 8) *(uint64_t*)((char*)buf + i) = rng.next();
      uint64_t cursor = (uint64_t)w * (blocks / c.qd);
      per[w].reserve(n);
      for (uint64_t i = 0; i < n; i++) {
        uint64_t b = c.pattern == "rand" ? rng.next() % blocks : (cursor++ % blocks);
        bool is_read = c.rw == "read" || (c.rw == "mix" && rng.uni() < 0.7);
        double s = now_us();
        ssize_t got = is_read ? pread(fd, buf, c.block, b * c.block) : pwrite(fd, buf, c.block, b * c.block);
        double e = now_us();
        if (got != (ssize_t)c.block) { errs[w] = std::string(is_read ? "read" : "write") + " failed or came back short"; break; }
        TraceRow t;
        t.t_us = s - t0;
        t.lat_us = e - s;
        per[w].push_back(t);
      }
      free(buf);
    });
  }
  for (auto& t : th) t.join();
  double t1 = now_us();
  close_fd();
  for (auto& e : errs) if (!e.empty()) throw std::runtime_error(e);
  std::vector<TraceRow> all;
  for (auto& p : per) all.insert(all.end(), p.begin(), p.end());
  std::sort(all.begin(), all.end(), [](const TraceRow& a, const TraceRow& b) { return a.t_us < b.t_us; });
  if (duration_us) *duration_us = t1 - t0;
  return all;
}

// ---- root cause analysis ---------------------------------------------------

static double median(std::vector<double> v) {
  if (v.empty()) return 0;
  std::sort(v.begin(), v.end());
  return v[v.size() / 2];
}

Rca analyze(const std::vector<TraceRow>& rows, uint32_t block, double duration_us) {
  Rca r;
  r.n = rows.size();
  if (rows.empty()) { r.verdict = "empty trace"; return r; }
  std::vector<double> lat;
  for (auto& x : rows) lat.push_back(x.lat_us);
  r.s = summarize(lat, duration_us, block);

  // Slow ops: more than twice the median. Group them in time into events.
  double thr = 2 * r.s.p50;
  std::vector<double> ts;
  for (auto& x : rows) if (x.lat_us > thr) ts.push_back(x.t_us);
  std::sort(ts.begin(), ts.end());
  r.slow_ops = ts.size();
  double gap = 10 * r.s.p50;
  std::vector<double> centers;
  double sum = 0; size_t cnt = 0;
  for (size_t i = 0; i < ts.size(); i++) {
    if (cnt && ts[i] - ts[i - 1] > gap) { centers.push_back(sum / cnt); sum = 0; cnt = 0; }
    sum += ts[i]; cnt++;
  }
  if (cnt) centers.push_back(sum / cnt);
  r.events = centers.size();
  if (centers.size() >= 4) {
    std::vector<double> gaps;
    for (size_t i = 1; i < centers.size(); i++) gaps.push_back(centers[i] - centers[i - 1]);
    double mean = 0;
    for (double g : gaps) mean += g;
    mean /= gaps.size();
    double var = 0;
    for (double g : gaps) var += (g - mean) * (g - mean);
    r.period_us = median(gaps);
    r.period_cv = mean > 0 ? std::sqrt(var / gaps.size()) / mean : 0;
    r.periodic = r.period_cv < 0.25;
  }

  // Where the extra latency of the worst 1% sits, stage by stage.
  r.has_stages = rows[0].host_us >= 0;
  if (r.has_stages) {
    std::vector<double> h, d, s;
    double ht = 0, dt = 0, st = 0; size_t tn = 0;
    for (auto& x : rows) {
      h.push_back(x.host_us); d.push_back(x.devq_us); s.push_back(x.service_us);
      if (x.lat_us >= r.s.p99) { ht += x.host_us; dt += x.devq_us; st += x.service_us; tn++; }
    }
    double eh = std::max(0.0, ht / tn - median(h)), ed = std::max(0.0, dt / tn - median(d)), es = std::max(0.0, st / tn - median(s));
    double tot = eh + ed + es;
    if (tot > 0) { r.host_pct = 100 * eh / tot; r.devq_pct = 100 * ed / tot; r.service_pct = 100 * es / tot; }
  }

  char buf[200];
  if (r.periodic) {
    std::snprintf(buf, sizeof buf, "periodic stall about every %.1f ms (%zu events, spread %.2f)", r.period_us / 1000, r.events, r.period_cv);
    r.verdict = buf;
  } else if (r.slow_ops == 0) {
    r.verdict = "no slow ops: latency stays within 2x of the median";
  } else if (r.has_stages && r.devq_pct + r.service_pct > 60) {
    r.verdict = "tail is queueing inside the device, no periodic stall";
  } else if (r.has_stages && r.host_pct > 60) {
    r.verdict = "tail is the host submission path";
  } else {
    r.verdict = "no periodic pattern in slow ops";
  }
  return r;
}

// ---- csv and histogram -----------------------------------------------------

void write_csv(const std::string& path, const std::vector<TraceRow>& rows) {
  std::ofstream f(path);
  if (!f) throw std::runtime_error("cannot write " + path);
  bool st = !rows.empty() && rows[0].host_us >= 0;
  f << "t_us,lat_us" << (st ? ",host_us,devq_us,service_us" : "") << "\n";
  f.setf(std::ios::fixed);
  f.precision(3);
  for (auto& r : rows) {
    f << r.t_us << "," << r.lat_us;
    if (st) f << "," << r.host_us << "," << r.devq_us << "," << r.service_us;
    f << "\n";
  }
}

std::vector<TraceRow> read_csv(const std::string& path) {
  std::ifstream f(path);
  if (!f) throw std::runtime_error("cannot read " + path);
  std::string line;
  if (!std::getline(f, line)) throw std::runtime_error("empty file " + path);
  std::vector<std::string> cols;
  std::stringstream hs(line);
  std::string c;
  while (std::getline(hs, c, ',')) cols.push_back(c);
  auto idx = [&](const char* n) { for (size_t i = 0; i < cols.size(); i++) if (cols[i] == n) return (int)i; return -1; };
  int it = idx("t_us"), il = idx("lat_us"), ih = idx("host_us"), id = idx("devq_us"), is = idx("service_us");
  if (it < 0 || il < 0) throw std::runtime_error("trace needs t_us and lat_us columns");
  std::vector<TraceRow> rows;
  while (std::getline(f, line)) {
    if (line.empty()) continue;
    std::vector<double> v;
    std::stringstream ls(line);
    while (std::getline(ls, c, ',')) v.push_back(std::atof(c.c_str()));
    if ((int)v.size() < (int)cols.size()) throw std::runtime_error("short row in " + path);
    TraceRow t;
    t.t_us = v[it]; t.lat_us = v[il];
    if (ih >= 0 && id >= 0 && is >= 0) { t.host_us = v[ih]; t.devq_us = v[id]; t.service_us = v[is]; }
    rows.push_back(t);
  }
  return rows;
}

std::vector<int> histogram(const std::vector<TraceRow>& rows) {
  std::vector<int> h(40, 0);
  for (auto& r : rows) {
    int b = r.lat_us < 1 ? 0 : (int)std::floor(2 * std::log2(r.lat_us));
    h[std::min(39, std::max(0, b))]++;
  }
  return h;
}

}  // namespace iotail
