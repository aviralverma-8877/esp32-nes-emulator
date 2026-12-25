"""Regression and benchmark harness for the emulator core (Windows host, PlatformIO MinGW).

  python harness.py test    SRC OUT               run every check on one tree
  python harness.py compare BASE CANDIDATE OUT    run both trees and report differences
  python harness.py bench   BASE CANDIDATE OUT    frame times (run on an idle machine)

SRC is a project root holding src/core.c and lib/nofrendo. OUT must be new or a previous
OUT of this script. Options: --only TEXT (ROM name regex), --reps N, --frames N, --no-build, --fresh.
compare exits 1 when it finds a regression or an unexplained difference.
"""
import argparse, array, collections, concurrent.futures as cf, hashlib, json, os, re, shutil, struct
import subprocess, sys, time, zipfile, zlib
from pathlib import Path
import fuzzrom

HERE = Path(__file__).resolve().parent
GCC = Path.home() / ".platformio/packages/toolchain-gccmingw32/bin/gcc.exe"
JOBS, TIMEOUT = 4, 40
LONG = {"cpu_timing_test6": 1500, "blargg_nes_cpu_test5": 3000, "ppu_vbl_nmi/ppu_vbl_nmi": 2400,
        "cpu_interrupts_v2/cpu_interrupts": 1800, "nestest": 900}
FLAGS = ["-w", "-O3", "-g", "-std=gnu99"]
BENCH = ["other/BladeBuster", "other/quantum_disco", "other/max-300", "240pee/240pee.nes", "other/firefly", "other/pulsar",
         "oam_stress/oam_stress"]

def pool(fn, items):
    with cf.ThreadPoolExecutor(JOBS) as ex:
        return list(ex.map(fn, items))

def env():
    e = dict(os.environ); e["PATH"] = str(GCC.parent) + os.pathsep + e["PATH"]; return e

def build(src, out, reuse=False):
    src, obj = Path(src).resolve(), out / "obj"
    exe = out / "runner.exe"
    if reuse and exe.exists():
        return exe
    lib = src / "lib/nofrendo"
    files = [src / "src/core.c", *sorted(lib.rglob("*.c")), HERE / "runner.c"]
    obj.mkdir(parents=True, exist_ok=True)
    def cc(f):
        o = obj / ("runner.o" if f.parent == HERE else "_".join(f.relative_to(src).parts) + ".o")
        extra = [] if f.parent == HERE else ["-include", str(HERE / "hostalloc.h")]
        r = subprocess.run([str(GCC), *FLAGS, *extra, "-I", str(lib), "-I", str(HERE), "-c", str(f), "-o", str(o)],
                           capture_output=True, text=True, env=env())
        return o, f, r
    done = pool(cc, files)
    bad = [f"{f}:\n{r.stderr}" for o, f, r in done if r.returncode]
    if bad:
        sys.exit("BUILD FAILED for " + str(src) + "\n" + "\n".join(bad))
    rsp = out / "link.rsp"
    rsp.write_text("\n".join('"' + o.as_posix() + '"' for o, _, _ in done))
    r = subprocess.run([str(GCC), "-g", "-static", "@" + rsp.as_posix(), "-o", str(exe)], capture_output=True, text=True, env=env())
    if r.returncode:
        sys.exit("LINK FAILED for " + str(src) + "\n" + r.stderr)
    return exe

def where(exe, eip):
    r = subprocess.run([str(GCC.with_name("addr2line.exe")), "-e", str(exe), "-fsi", eip], capture_output=True, text=True).stdout.split("\n")
    return " < ".join(f"{r[i].strip()} {r[i+1].strip()}" for i in range(0, min(len(r) - 1, 6), 2))

def mapper_of(h):
    return (h[6] >> 4) | (h[7] & 0xF0) if not any(h[12:16]) else h[6] >> 4

def supported(src):
    text = "".join(p.read_text(errors="replace") for p in (Path(src) / "lib/nofrendo/mappers").glob("*.c"))
    return {int(n) for n in re.findall(r"\.number\s*=\s*(\d+)", text)}

def prepare_roms(srcs, out):
    """Write test ROMs, synthetic mapper ROMs and malformed images. Returns {name: path} for each group."""
    d = out / "roms"; d.mkdir(parents=True, exist_ok=True)
    maps = set().union(*(supported(s) for s in srcs))
    suite, unsupported = {}, []
    with zipfile.ZipFile(HERE.parents[1] / "lib/nofrendo/docs/nes-test-roms-master.zip") as z:
        for n in z.namelist():
            if not n.endswith(".nes"): continue
            data, name = z.read(n), n.split("/", 1)[1]
            m = mapper_of(data)
            if m not in maps:
                unsupported.append((name, m)); continue
            p = d / re.sub(r"[^A-Za-z0-9._-]", "_", name); p.write_bytes(data); suite[name] = p
    smoke = HERE.parents[1] / "dist/ButtonTest.nes"
    if smoke.exists():
        p = d / "ButtonTest.nes"; p.write_bytes(smoke.read_bytes()); suite["ButtonTest.nes"] = p
    fuzz = {}
    for m in sorted(maps - {20, 31}):     # 20 is FDS and 31 NSF, neither is an iNES cartridge
        for kind, chr_banks in (("chrrom", 8), ("chrram", 0)):
            p = d / f"fuzz_{m:03d}_{kind}.nes"; p.write_bytes(fuzzrom.make(m, chr_banks)); fuzz[p.stem] = p
    bad = {}
    good = fuzzrom.make(0, 1, prg16=1)
    def add(name, data): p = d / f"bad_{name}.nes"; p.write_bytes(data); bad[name] = p
    for n in (0, 1, 4, 15): add(f"size{n}", good[:n])
    add("header_only", good[:16]); add("cut_in_prg", good[:16 + 8000]); add("cut_in_chr", good[:16 + 16384 + 100])
    add("one_byte_short", good[:-1]); add("wrong_magic", b"XES\x1a" + good[4:]); add("ff_header", b"NES\x1a" + b"\xff" * 12 + good[16:])
    def hdr(**k):
        h = bytearray(good)
        for i, v in k.items(): h[int(i[1:])] = v
        return bytes(h)
    add("no_prg", hdr(b4=0)); add("no_prg_no_chr", hdr(b4=0, b5=0)); add("prg_255", hdr(b4=255)); add("chr_255", hdr(b5=255))
    add("trainer_flag", hdr(b6=good[6] | 4)); add("nes20", hdr(b7=8)); add("fourscreen", hdr(b6=good[6] | 8))
    add("mapper_255", hdr(b6=0xF0, b7=0xF0)); add("mapper_6", hdr(b6=0x60)); add("fds_magic", b"FDS\x1a" + good[4:]); add("nsf_magic", b"NESM\x1a" + good[5:])
    add("mapper20", hdr(b6=0x40, b7=0x10)); add("mapper31", hdr(b6=0xF0, b7=0x10))
    for m in sorted(maps - {20, 31}):
        add(f"tiny_m{m:03d}", hdr(b6=(m & 15) << 4 | 1, b7=m & 0xF0))
        add(f"tiny_noprgchr_m{m:03d}", hdr(b6=(m & 15) << 4 | 1, b7=m & 0xF0, b5=0)[:16 + 16384])
    return suite, fuzz, bad, unsupported

def call(exe, args, base, timeout=TIMEOUT):
    """Run the runner; parse base.txt. Result dict always has 'outcome'."""
    t = time.time()
    for ext in (".txt", ".bin"): Path(str(base) + ext).unlink(missing_ok=True)
    try:
        rc = subprocess.run([str(exe), *map(str, args)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=timeout).returncode
    except subprocess.TimeoutExpired:
        rc = "timeout"
    r = collections.OrderedDict(lines=[]); f = Path(str(base) + ".txt")
    for line in f.read_text(errors="replace").splitlines() if f.exists() else []:
        k, _, v = line.partition(" "); r["lines"].append(line); r.setdefault(k, v)
    if rc == "timeout": r["outcome"] = "TIMEOUT"
    elif "crash" in r:
        m = re.search(r"eip (\w+)", r["crash"]); r["outcome"] = "CRASH"; r["crash"] += " @ " + where(exe, m[1]) + "".join(" <- " + where(exe, x).split(" < ")[0] for x in r.get("crash_stack", "").split())
    elif "harness_error" in r: r["outcome"] = "HARNESS ERROR " + r["harness_error"]
    elif rc or "done" not in r: r["outcome"] = f"EXIT {rc}"
    elif "rejected" in r: r["outcome"] = "rejected"
    else: r["outcome"] = "ok"
    r["secs"] = round(time.time() - t, 2)
    return r

def records(base):
    a = array.array("I"); f = Path(str(base) + ".bin")
    if f.exists(): a.frombytes(f.read_bytes()[: f.stat().st_size // 12 * 12])
    return a

def verdict(name, r):
    """pass, fail, or none (demo without a self-check)."""
    if r["outcome"] != "ok": return r["outcome"]
    if re.match(r"(scanline|tvpass)", name): return "none"   # demos whose text mentions errors
    if "blargg" in r:
        code = int(r["blargg"].split()[0])
        return "pass" if code == 0 else "incomplete" if code >= 0x80 else "fail"
    s = (r.get("screen0", "") + " " + r.get("screen1", ""))
    if re.search(r"fail|error", s, re.I): return "fail"
    if re.search(r"passed|all tests complete", s, re.I): return "pass"
    if re.match(r"(blargg_apu|pal_apu|blargg_ppu|sprite_hit|sprite_over|vbl_nmi|branch_t|dmc_tests|mmc3_irq)", name):
        m = re.search(r"\$([0-9A-F]{2})\b", s)
        if m: return "pass" if m[1] == "01" else "fail"
    return "none"

def diff(a, b, drawn_only_period=0):
    """First frame where each column differs, over the common length. Column order: video, ram, state."""
    n = min(len(a), len(b)) // 3; first = [None] * 3; count = [0] * 3
    if a[:n * 3] == b[:n * 3] and not drawn_only_period: return first, count, n
    for c in range(3):
        for f in range(n):
            if c == 0 and drawn_only_period and f % drawn_only_period: continue
            if a[f * 3 + c] != b[f * 3 + c]:
                count[c] += 1
                if first[c] is None: first[c] = f
    return first, count, n

def tree_key(src, only):
    """Identifies everything a result depends on, so unchanged trees need not be run again."""
    h = hashlib.sha256(repr((only, FLAGS)).encode()); src = Path(src)
    for f in [src / "src/core.c", *sorted((src / "lib/nofrendo").rglob("*.[ch]")), *sorted(HERE.glob("*.[pch]*"))]:
        if f.is_file(): h.update(f.name.encode() + b"\0" + f.read_bytes())
    return h.hexdigest()

def run_tree(src, exe, out, groups, only="", fresh=False):
    suite, fuzz, bad = groups
    d = out / "runs"; key = tree_key(src, only) + str(exe.stat().st_mtime_ns if fresh else ""); cache = out / "results.json"
    if not fresh and cache.exists():
        c = json.loads(cache.read_text())
        if c["key"] == key:
            print(f"  {src}: unchanged, using the stored results (--fresh reruns them)")
            return {(n, v): r for n, v, r in c["results"]}
    cache.unlink(missing_ok=True)
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    jobs = []
    for name, p in {**suite, **fuzz}.items():
        if not re.search(only, name): continue
        fr = 240 if name in fuzz else next((v for k, v in LONG.items() if k in name), 500)
        for period in (1, 2, 4): jobs.append((name, f"p{period}", ["run", p, None, fr, period] + (["limit=900"] if period > 1 else []), p))
        if name in fuzz or re.search(r"BladeBuster|high-hopes|240pee/|mmc5|nestest|firefly|oam3|test28|Button", name):
            f2 = min(fr, 240)
            other = fuzz.get("fuzz_004_chrram", p)
            jobs.append((name, "again", ["run", p, None, f2, 1, f"pre={p}"], p))       # same cartridge twice
            jobs.append((name, "after", ["run", p, None, f2, 1, f"pre={other}"], p))   # after another cartridge
            jobs.append((name, "fill", ["run", p, None, f2, 1, "fill=165"], p))        # dirty heap, as on the device
    for name, p in bad.items():
        if re.search(only, name): jobs.append(("bad:" + name, "p1", ["run", p, None, 30, 1], p))
    if not only or re.search(only, "life:mixed life:rejects oom:start"):
        good = [p for n, p in fuzz.items()][:12]
        jobs += [("life:mixed", "p1", ["life", None, 200, *good, *list(suite.values())[:6]], None),
                 ("life:rejects", "p1", ["life", None, 200, bad["mapper_255"], bad["wrong_magic"], good[0]], None),
                 ("oom:start", "p1", ["oom", good[0], None], None)]
    def one(j):
        name, var, args, p = j
        base = d / (re.sub(r"[^A-Za-z0-9._-]", "_", name) + "." + var)
        r = call(exe, [base if a is None else a for a in args], base); r["base"] = str(base); r["rom"] = str(p)
        return (name, var), r
    # Long ones first keeps the pool busy to the end.
    jobs.sort(key=lambda j: -(j[2][3] if j[2][0] == "run" else 9999))
    res = dict(pool(one, jobs))
    cache.write_text(json.dumps({"key": tree_key(src, only), "results": [(n, v, r) for (n, v), r in res.items()]}))
    return res

def analyse(res, exe):
    """Per-tree summary: name -> dict of facts that compare works on."""
    s = {}
    for (name, var), r in res.items():
        if var != "p1": continue
        e = s[name] = {"verdict": verdict(name, r), "problems": {}}
        P = e["problems"]
        def add(k, v): P.setdefault(k, v)
        for v in ("p1", "p2", "p4", "again", "after", "fill"):
            q = res.get((name, v))
            if not q: continue
            if q["outcome"] not in ("ok", "rejected"): add("crash" if "CRASH" in q["outcome"] else q["outcome"], f"[{v}] {q.get('crash', '')}")
            if int(q.get("leak_blocks", 0)): add("leak", f"[{v}] {q['leak_blocks']} blocks")
            if int(q.get("bad_frees", 0)): add("bad free", f"[{v}] " + q.get("bad_free", ""))
            if int(q.get("row_errors", 0)): add("row order", f"[{v}] {q['row_errors']} bad frames")
            for l in q["lines"]:
                if l.startswith("rom_write_site"):
                    _, eip, _, n, _, off, _, fr = l.split()
                    site = where_cached(exe, eip)
                    add("flash write " + re.sub(r":\d+", "", site.split(" < ")[0]), f"[{v}] {n}x from frame {fr}, image offset {off}: {site}")
                if l.startswith("oom_"):
                    if not l.startswith("oom_points"): add(l, "")
        a = records(res[(name, "p1")]["base"])
        for v, per in (("p2", 2), ("p4", 4), ("again", 0), ("after", 0), ("fill", 0)):
            if (name, v) not in res or not a: continue
            first, count, n = diff(a, records(res[(name, v)]["base"]), per)
            if any(f is not None for f in first):
                kind = {"p2": "skip 1-in-2 differs", "p4": "skip 1-in-4 differs", "again": "restart differs", "after": "cartridge change differs", "fill": "uninitialised heap"}[v]
                add(kind, "first video/ram/state frame " + "/".join("-" if f is None else str(f) for f in first) + f", frames {count} of {n}")
        if (name, "p4") in res and a:
            # 1-in-2 against 1-in-4: emulated state only, plus the frames both draw.
            first, count, n = diff(records(res[(name, "p2")]["base"]), records(res[(name, "p4")]["base"]), 4)
            if any(f is not None for f in first):
                add("1-in-2 and 1-in-4 disagree", "first video/ram/state frame " + "/".join("-" if f is None else str(f) for f in first) + f", frames {count} of {n}")
    return s

_where = {}
def where_cached(exe, eip):
    k = (str(exe), eip)
    if k not in _where: _where[k] = where(exe, eip)
    return _where[k]

def text_of(r):
    if "blargg" in r: return r["blargg"][:160]
    return re.sub(r"\s+", " ", r.get("screen0", ""))[:120]

def png(path, px, w=256, h=240):
    raw = b"".join(b"\0" + b"".join(bytes(((p >> 11) << 3, (p >> 5 & 63) << 2, (p & 31) << 3)) for p in px[y * w:(y + 1) * w]) for y in range(h))
    ch = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + ch(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + ch(b"IDAT", zlib.compress(raw)) + ch(b"IEND", b""))

def inspect(exes, rom, frame, out, tag):
    """Replay both trees to one frame and describe how it differs."""
    d = out / "diffs"; d.mkdir(exist_ok=True); data = []
    for i, exe in enumerate(exes):
        base = d / f"{tag}.{'AB'[i]}"
        call(exe, ["run", rom, base, frame + 1, 1, f"dump={frame}"], base)
        f = Path(str(base) + ".dump")
        if not f.exists(): return "no dump"
        b = f.read_bytes(); px = array.array("H"); px.frombytes(b[:122880]); png(Path(str(base) + ".png"), px); data.append((px, b[122880:]))
    (pa, ra), (pb, rb) = data
    px = [i for i in range(61440) if pa[i] != pb[i]]; s = []
    if px: s.append(f"{len(px)} px, x {min(i%256 for i in px)}-{max(i%256 for i in px)}, y {px[0]//256}-{px[-1]//256}")
    for nm, lo, hi in (("RAM", 0, 2048), ("nametable", 2048, 6144), ("OAM", 6144, 6400)):
        k = [i - lo for i in range(lo, hi) if ra[i] != rb[i]]
        if k: s.append(f"{nm} {len(k)} bytes, first ${k[0]:03X} {ra[lo+k[0]]:02X}->{rb[lo+k[0]]:02X}")
    return "; ".join(s) or "no pixel, RAM, nametable or OAM difference: a missing row, registers, cartridge RAM or timing"

def summary(title, s, res):
    print(f"\n== {title} ==")
    c = collections.Counter(("bad images" if n[:4] == "bad:" else "life/oom" if n[:4] in ("life", "oom:") else "mapper fuzz" if n[:5] == "fuzz_" else "test ROMs", e["verdict"]) for n, e in s.items())
    for (g, v), n in sorted(c.items()): print(f"  {g:12} {v:12} {n}")

def list_problems(s):
    by = collections.defaultdict(list)
    for n, e in s.items():
        for k, v in e["problems"].items(): by[k].append((n, v))
    for k, v in sorted(by.items(), key=lambda t: -len(t[1])):
        print(f"\n  {k}: {len(v)}")
        for n, t in v[:6]: print(f"    {n}  {t}")
        if len(v) > 6: print("    also " + ", ".join(n for n, _ in v[6:])[:600])

def save(out, tag, s, res):
    (out / f"{tag}.json").write_text(json.dumps({n: {**e, "text": text_of(res[(n, 'p1')])} for n, e in s.items()}, indent=1))

def cmd_test(a, out):
    exe = build(a.trees[0], out / "A", a.no_build); *g, uns = prepare_roms(a.trees, out)
    res = run_tree(a.trees[0], exe, out / "A", g, a.only, a.fresh); s = analyse(res, exe); save(out, "A", s, res)
    summary(a.trees[0], s, res)
    for v in ("fail", "incomplete", "TIMEOUT", "CRASH"):
        l = [n for n, e in s.items() if e["verdict"] == v and n[:4] != "bad:"]
        if l: print(f"\n  {v}:"); [print(f"    {n}  {text_of(res[(n,'p1')])}") for n in sorted(l)]
    print("\n  passes: " + ", ".join(sorted(n for n, e in s.items() if e["verdict"] == "pass")))
    print("  unsupported mapper, not run: " + ", ".join(f"{n} ({m})" for n, m in uns))
    list_problems(s)
    return 0

def cmd_compare(a, out):
    exes = pool(lambda i: build(a.trees[i], out / "AB"[i], a.no_build), (0, 1))
    *g, uns = prepare_roms(a.trees, out)
    R = [run_tree(a.trees[i], exes[i], out / "AB"[i], g, a.only, a.fresh) for i in (0, 1)]
    S = [analyse(R[i], exes[i]) for i in (0, 1)]
    for i in (0, 1): save(out, "AB"[i], S[i], R[i]); summary("AB"[i] + " " + a.trees[i], S[i], R[i])
    worse, better, changed = [], [], []
    rank = {"pass": 3, "none": 2, "ok": 2, "rejected": 2, "fail": 1, "incomplete": 1}
    for n in S[0]:
        x, y = S[0][n], S[1][n]; ra, rb = R[0][(n, "p1")], R[1][(n, "p1")]
        vx, vy = rank.get(x["verdict"], 0), rank.get(y["verdict"], 0)
        if x["verdict"] != y["verdict"]:
            (worse if vy < vx else better if vy > vx else changed).append(f"{n}: {x['verdict']} -> {y['verdict']}  | {text_of(ra)} -> {text_of(rb)} {rb.get('crash','')}")
        for k in y["problems"].keys() - x["problems"].keys(): worse.append(f"{n}: new problem: {k}  {y['problems'][k]}")
        if vy: # a crashed run hides problems rather than fixing them
          for k in x["problems"].keys() - y["problems"].keys(): better.append(f"{n}: fixed: {k}  (was {x['problems'][k]})")
    for n in S[0]:
        ra, rb = R[0][(n, "p1")], R[1][(n, "p1")]
        first, count, c = diff(records(ra["base"]), records(rb["base"]))
        if any(f is not None for f in first): changed.append((n, first, count, c, ra["rom"]))
        elif (n, "p4") in R[0] and (skip := [(v, d) for v in ("p2", "p4") for d in [diff(records(R[0][(n, v)]["base"]), records(R[1][(n, v)]["base"]))] if any(f is not None for f in d[0])]):
            # Same when every frame is drawn, different when frames are skipped as on the device.
            changed.append(f"{n}: only with skipped frames: " + "; ".join(f"1 in {v[1]} first video/ram/state frame " + "/".join("-" if f is None else str(f) for f in d[0]) + f", frames {d[1]} of {d[2]}" for v, d in skip))
        elif len(records(ra["base"])) != len(records(rb["base"])): changed.append(f"{n}: frame count {ra.get('frames')} -> {rb.get('frames')}")
    print(f"\n== REGRESSIONS: {len(worse)} =="); [print("  " + w) for w in worse]
    print(f"\n== IMPROVEMENTS: {len(better)} =="); [print("  " + w) for w in better[:80]]
    if len(better) > 80: print(f"  ... {len(better) - 80} more, see A.json and B.json")
    print(f"\n== OUTPUT CHANGES TO JUDGE: {len(changed)} ==")
    hv = [c for c in changed if not isinstance(c, str)]
    for c in changed:
        if isinstance(c, str): print("  " + c)
    det = dict(zip([h[0] for h in hv[:a.detail]], pool(lambda h: inspect(exes, h[4], min(f for f in h[1] if f is not None), out, re.sub(r"\W", "_", h[0])), hv[:a.detail])))
    for n, first, count, c, _ in hv:
        f = "/".join("-" if v is None else str(v) for v in first)
        print(f"  {n}: first video/ram/state frame {f}; changed frames {count} of {c}; now {S[1][n]['verdict']}" + (f"\n      {det[n]}" if n in det else ""))
    if hv: print(f"  images of the first differing frames: {out / 'diffs'}")
    print("\nRESULT: " + ("REGRESSIONS" if worse else "CHANGES TO JUDGE" if changed else "NO DIFFERENCES" if not better else "IMPROVEMENTS ONLY"))
    return 1 if worse or changed else 0

def pct(v, q):
    v = sorted(v); return v[min(len(v) - 1, int(q * len(v)))]

def cmd_bench(a, out):
    exes = pool(lambda i: build(a.trees[i], out / "AB"[i], a.no_build), (0, 1))
    suite = prepare_roms(a.trees, out)[0]; d = out / "bench"; d.mkdir(exist_ok=True); report = {}
    roms = [(n, p) for n, p in suite.items() if (re.search(a.only, n) if a.only else any(b in n for b in BENCH))]
    data = collections.defaultdict(list); noisy = set()
    for rep in range(a.reps):
        for n, p in roms:
            for per in (1, 2, 4):
                for i in ((0, 1) if rep % 2 == 0 else (1, 0)):
                    base = d / f"{p.stem}.{per}.{'AB'[i]}"
                    r = call(exes[i], ["bench", p, base, 120, a.frames, per], base)
                    if r["outcome"] != "ok": sys.exit(f"bench {n} {'AB'[i]}: {r['outcome']} {r.get('crash','')}")
                    if r.get("rom_writes", "0") != "0": noisy.add(n)
                    v = array.array("I"); v.frombytes(Path(str(base) + ".bin").read_bytes()); data[n, per, i].append(v)
    print(f"\nThread time per frame in kcycles (host x86, not ESP32). Each frame is the minimum over {a.reps} runs,\n"
          "so a spike must repeat in every run to count. 'spread' is the run-to-run range of the medians.\n")
    print(f"{'ROM':26}{'draw':7}{'frame':8}{'tree':5}{'median':>8}{'p95':>8}{'p99':>8}{'worst':>8}{'worst us':>9}{'spread':>8}{'B/A':>7}")
    ratios = collections.defaultdict(list)
    for n, p in roms:
        for per in (1, 2, 4):
            for kind in ("drawn", "skipped"):
                idx = [f for f in range(a.frames) if ((f + 120) % per == 0) == (kind == "drawn")]
                if not idx: continue
                med = []
                for i in (0, 1):
                    runs = data[n, per, i]
                    cyc = [min(r[f * 2] for r in runs) / 1000 for f in idx]; us = [min(r[f * 2 + 1] for r in runs) / 1000 for f in idx]
                    ms = [pct([r[f * 2] / 1000 for f in idx], .5) for r in runs]; med.append(pct(cyc, .5))
                    ratio = f"{med[1]/med[0]:7.2f}" if i else ""
                    print(f"{n[:25]:26}{'1 in '+str(per):7}{kind:8}{'AB'[i]:5}{pct(cyc,.5):8.0f}{pct(cyc,.95):8.0f}{pct(cyc,.99):8.0f}{max(cyc):8.0f}{max(us):9.0f}{(max(ms)-min(ms))/med[-1]*100:7.0f}%{ratio}")
                    report[f"{n}|{per}|{kind}|{'AB'[i]}"] = cyc
                ratios[per, kind].append(med[1] / med[0])
    if noisy: print("\nDo not trust the tail for " + ", ".join(sorted(noisy)) + ": it writes to ROM and the harness traps each write.")
    print("\nMedian over ROMs of B/A (below 1 is faster):")
    for (per, kind), v in sorted(ratios.items()): print(f"  1 in {per} {kind:8} {pct(v,.5):.3f}  range {min(v):.3f}-{max(v):.3f}")
    (out / "bench.json").write_text(json.dumps(report))
    return 0

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("cmd", choices=["test", "compare", "bench"]); ap.add_argument("trees", nargs="+"); ap.add_argument("out")
    ap.add_argument("--only", default=""); ap.add_argument("--reps", type=int, default=5); ap.add_argument("--frames", type=int, default=480)
    ap.add_argument("--detail", type=int, default=24); ap.add_argument("--no-build", action="store_true"); ap.add_argument("--fresh", action="store_true", help="ignore stored results")
    a = ap.parse_args()
    if len(a.trees) != (1 if a.cmd == "test" else 2): ap.error("wrong number of source trees")
    out = Path(a.out).resolve(); mark = out / ".harness"
    if out.exists() and any(out.iterdir()) and not mark.exists(): sys.exit(f"{out} is not empty and was not made by this script")
    out.mkdir(parents=True, exist_ok=True); mark.touch()
    t = time.time(); rc = {"test": cmd_test, "compare": cmd_compare, "bench": cmd_bench}[a.cmd](a, out)
    print(f"({time.time() - t:.0f} s)"); sys.exit(rc)

if __name__ == "__main__":
    main()
