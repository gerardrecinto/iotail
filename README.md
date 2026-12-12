# iotail

**Live site:** [https://gerardrecinto.github.io/iotail/](https://gerardrecinto.github.io/iotail/)

C++17 tool for storage tail latency. `bench` does real pread and pwrite I/O, `sim` models the host doorbell and a multi-channel device in front of it, and `rca` reads a latency trace and says whether the p99.9 is queueing, the host path, or a periodic stall. No dependencies.

## Why

Average latency hides the problems. A device that stalls for 1.5 ms every 10 ms looks fine at p50 and wrecks p99.9, and a queue depth past the knee adds latency without adding throughput. This tool reproduces both, then finds them from the trace alone.

## Run it

```bash
git clone https://github.com/gerardrecinto/iotail && cd iotail
cmake -S . -B build && cmake --build build && ctest --test-dir build
./build/iotail sim --qd 32 --batch 8 --ops 60000 --gc-period-us 10000 --gc-stall-us 1500 --rca
```

```
{"mode":"sim","qd":32,"channels":16,"batch":8,"block":4096,"ops":60000,"iops":151196,"mb_s":619.3,"mean_us":211.6,"p50_us":180.8,"p90_us":198.0,"p99_us":1681.5,"p999_us":1700.7,"max_us":1714.9,"rca":{"n":60000,"slow_ops":1248,"events":39,"periodic":true,"period_us":9998.7,"period_cv":0.001,"stages":true,"host_pct":0.0,"devq_pct":50.0,"service_pct":50.0,"verdict":"periodic stall about every 10.0 ms (39 events, spread 0.00)"}}
```

Real I/O, then analyze the trace it wrote:

```bash
./build/iotail bench --file bench.dat --qd 4 --ops 20000 --rw mix --trace t.csv --rca
./build/iotail rca t.csv
```

Add `--direct` to bypass the page cache (`O_DIRECT` on Linux, `F_NOCACHE` on macOS). Without it, reads come from memory and you are not measuring a disk. On macOS `F_NOCACHE` is a hint and small files can still be served from the drive cache, so take device numbers on Linux. If `O_DIRECT` is not supported where the file lives (tmpfs, some network mounts) it says so and exits.

Options for `sim`: `--qd`, `--channels` (16), `--batch` (1), `--ops`, `--block` (4096), `--base-us` (80), `--mb-per-s` (400 per channel), `--jitter` (0.2), `--submit-us` (8), `--gc-period-us`, `--gc-stall-us`, `--seed`, `--trace FILE`, `--rca`. `bench`: `--file`, `--size-mb`, `--block`, `--qd`, `--ops`, `--rw read|write|mix`, `--pattern rand|seq`, `--direct`, `--trace`, `--rca`. `sweep` prints 216 simulated runs as JSON for the site.

## How it works

| Piece | Where |
|---|---|
| Closed loop: `qd` I/Os always outstanding. The host pays one doorbell cost (8 us) plus 0.3 us per I/O in the batch, so batching raises the host limit | `simulate()` |
| Device: 16 channels, each I/O takes base plus transfer time with jitter. A stall pauses every channel and stretches I/Os already running | `skip_stall()`, `advance()` |
| Each I/O records host wait, device queue wait and service time | `TraceRow` |
| bench: one thread per queue slot, aligned buffers, `pread` and `pwrite`, per-I/O timestamps | `run_bench()` |
| rca: groups I/Os slower than 2x the median into events, takes the gaps between events, calls it periodic when they vary by under 25%, and splits the worst 1% by stage | `analyze()` |

On the default device the knee at 4 KB is queue depth 16. With one I/O per doorbell the host tops out near 120k IOPS and the device could do 177k. At 8 per doorbell it reaches 177k.

## Tests

`ctest` runs `tests/test_iotail.cpp`:

- percentiles are exact nearest-rank
- the same seed gives the same run
- IOPS times mean latency equals the queue depth within 2%, with and without stalls (this catches accounting bugs in the simulator)
- one I/O at a time with no jitter has latency equal to the sum of its parts
- a deep queue reaches channels over service time within 3%
- batching beats single doorbells by 30% or more when the host is the limit
- an injected stall raises p99.9 more than 3x and the analyzer finds a period within 10%; without a stall it reports no slow ops
- bad settings are refused, a trace survives a CSV round trip, and a real read and write run completes on a temporary file

CI runs these on Linux and macOS, plus an ASan and UBSan job on Linux.

## Limits

- The simulator is a model with one fixed device shape. It shows the mechanics (host limit, device limit, stalls), not any real drive's numbers.
- `bench` uses blocking I/O with one thread per queue slot. It is not io_uring or libaio, so very high queue depths cost thread overhead.
- A real trace has no stage columns, so the stage split only works on simulated traces.
- No kernel-level or NVMe-level measurement. Everything is userspace.

## License

MIT
