"""Frame pacing model for the firmware main loop. ESP32 costs are ASSUMPTIONS until measured.

  python pacing.py                      sweep of the baseline and decoupled designs
  python pacing.py --design blocking  --skip-ms 7 --draw-ms 12 --draw-every 4
  python pacing.py --design decoupled --skip-ms 7 --draw-ms 12 --draw-every 2 --buffer-rows 16

blocking   src/main.cpp as shipped: emulation and SPI in turn on one core, delay(1) after each frame,
           delay(1) polling before the deadline, deadline reset when more than --resync-ms late.
decoupled  the emulator queues rows, another core sends them. The emulator waits only when the queue
           (--buffer-rows, 240 = one full picture) is full. --when-busy skip leaves a due picture out
           if more than --max-lag-rows rows are still queued; wait always draws it.
--late-skip-ms N leaves a due picture out when emulation is over N ms late (0 = never).
"""
import argparse, json, random, statistics as st

def params(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a = p.add_argument
    a("--design", choices=["blocking", "decoupled"]); a("--seconds", type=float, default=30)
    a("--skip-ms", type=float, default=8, help="assumed cost of an undrawn frame")
    a("--draw-ms", type=float, default=13, help="assumed cost of a drawn frame without SPI")
    a("--spi-ms", type=float, default=30.72, help="320x240x16 bits at 40 MHz"); a("--draw-every", type=int, default=4)
    a("--spi-overhead", type=float, default=.03, help="extra SPI time as a fraction"); a("--convert-ms", type=float, default=0, help="per picture work on the display core")
    a("--loop-ms", type=float, default=.15, help="input polling and other loop work"); a("--tail-delay", type=int, default=1, help="delay(n) after each frame, ms ticks")
    a("--resync-ms", type=float, default=150); a("--resync-to-ms", type=float, default=0, help="lateness kept after a resync")
    a("--buffer-rows", type=int, default=16); a("--chunk-rows", type=int, default=4)
    a("--when-busy", choices=["wait", "skip"], default="wait"); a("--max-lag-rows", type=int, default=0); a("--late-skip-ms", type=float, default=0)
    a("--jitter", type=float, default=.1, help="random cost variation, fraction"); a("--spike-every", type=int, default=0); a("--spike-ms", type=float, default=0)
    a("--trace", help="bench.json; replays its frame cost shape scaled to the medians above"); a("--trace-key", help="for example 'other/BladeBuster.nes|1|drawn|A'")
    return p.parse_args(argv)

def simulate(o):
    P = 1000 / 60 + .0003; rnd = random.Random(1); shape = None      # firmware adds 16667 us
    if o.trace:
        v = json.load(open(o.trace))[o.trace_key]; m = st.median(v); shape = [x / m for x in v]
    K = 240 // o.chunk_rows; cap = max(1, o.buffer_rows // o.chunk_rows); lag = o.max_lag_rows // o.chunk_rows
    spi = o.spi_ms * (1 + o.spi_overhead) + (o.convert_ms if o.design == "decoupled" else 0)
    t = 0.; deadline = 0.; n = 0; shown = []; done = []; starts = []; resyncs = waited = 0; frame_time = []
    def delay(t, ticks):      # FreeRTOS wakes on a 1 ms tick boundary
        return (int(t + 1e-9) + ticks) * 1. if ticks else t
    while t < o.seconds * 1000:
        t += o.loop_ms
        if t < deadline: t = delay(t, 1); continue
        if t - deadline > o.resync_ms: deadline = t - o.resync_to_ms; resyncs += 1
        late = t - deadline; deadline += P; t0 = t; starts.append(t)
        draw = n % o.draw_every == 0
        if draw and o.late_skip_ms and late > o.late_skip_ms: draw = False
        if draw and o.design == "decoupled" and o.when_busy == "skip" and sum(d > t for d in done[-cap - 1:]) > lag: draw = False
        cost = (o.draw_ms if draw else o.skip_ms) * (shape[n % len(shape)] if shape else 1 + rnd.uniform(-o.jitter, o.jitter))
        if o.spike_every and n % o.spike_every == o.spike_every - 1: cost += o.spike_ms
        if not draw: t += cost
        elif o.design == "blocking": t += cost + spi; shown.append(t)
        else:
            for k in range(K):
                t += cost / K
                if len(done) >= cap and done[-cap] > t: waited += done[-cap] - t; t = done[-cap]
                done.append(max(t, done[-1] if done else 0) + spi / K)
            shown.append(done[-1])
        frame_time.append(t - t0); n += 1; t = delay(t, o.tail_delay)
    gaps = sorted(b - a for a, b in zip(shown, shown[1:])) or [0]
    q = lambda v, f: sorted(v)[min(len(v) - 1, int(f * len(v)))]
    step = [b - a for a, b in zip(starts, starts[1:])]
    return dict(emu_fps=n / t * 1000, shown_fps=len(shown) / t * 1000, gap_med=q(gaps, .5), gap_p5=q(gaps, .05), gap_p95=q(gaps, .95), gap_max=gaps[-1],
                gap_sd=st.pstdev(gaps), step_p5=q(step, .05), step_p95=q(step, .95), resyncs=resyncs, wait_ms=waited / max(1, len(shown)), slowest=max(frame_time))

HEAD = f"{'design':38}{'skip':>5}{'draw':>5} |{'emu':>6}{'shown':>6} |{'gap med':>8}{'p5':>6}{'p95':>6}{'max':>6}{'sd':>6} |{'step p5':>8}{'p95':>6} |{'wait':>5}{'resync':>7}"
def row(label, o):
    r = simulate(o)
    print(f"{label:38}{o.skip_ms:5.0f}{o.draw_ms:5.0f} |{r['emu_fps']:6.1f}{r['shown_fps']:6.1f} |{r['gap_med']:8.1f}{r['gap_p5']:6.1f}{r['gap_p95']:6.1f}{r['gap_max']:6.1f}{r['gap_sd']:6.1f} |{r['step_p5']:8.1f}{r['step_p95']:6.1f} |{r['wait_ms']:5.1f}{r['resyncs']:7d}")

if __name__ == "__main__":
    o = params()
    print("ESP32 costs are assumed, not measured. Times in ms. gap = time between finished pictures,\n"
          "step = time between starts of emulated frames, wait = emulator blocked on a full queue per picture.\n"); print(HEAD)
    if o.design: row(f"{o.design} 1 in {o.draw_every}", o)
    else:
        for skip, draw in ((5, 9), (8, 13), (11, 17), (14, 21)):
            for label, extra in (("baseline: blocking, 1 in 4", []), ("blocking, 1 in 2", ["--draw-every", "2"]),
                    ("decoupled 1 in 2, 16 rows, wait", ["--design", "decoupled", "--draw-every", "2"]),
                    ("decoupled 1 in 2, 80 rows, wait", ["--design", "decoupled", "--draw-every", "2", "--buffer-rows", "80"]),
                    ("decoupled 1 in 2, 240 rows, wait", ["--design", "decoupled", "--draw-every", "2", "--buffer-rows", "240"]),
                    ("decoupled 1 in 2, 240 rows, late skip", ["--design", "decoupled", "--draw-every", "2", "--buffer-rows", "240", "--late-skip-ms", "17"])):
                x = params(["--design", "blocking", *extra, "--skip-ms", str(skip), "--draw-ms", str(draw)]); row(label, x)
            print()
