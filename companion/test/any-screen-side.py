#!/usr/bin/env python3
"""Sidecar for the draft-3 (any screen) test with the real game on aka, beside the harness's game (same
XDG_RUNTIME_DIR; the module a test build (cc -DCHK_SOCKET_TEST), which also prints each pairing code to its stderr,
which the harness keeps in $OUT/stdout.txt). Every message goes to $OUT/side.jsonl, a summary to stdout.

  python3 any-screen-side.py [--reader DIR/dread-reader.py] [--set NAME]

Schedule, seconds after the first frame answer on the Unix socket (env overrides: T_PAIR, T_COST, T_HELD, T_LOCK,
T_READER, T_END):
  0        Unix hello: proto 0, proto_minor 3, auth_required false, caps tcp, pairing, strided; runtime abi 3
  3        TCP 127.0.0.1:47213: hello auth_required true; a read before auth is unauthorized; no events
  T_PAIR   TCP pair_begin with note "cert 0123456789abcdef" (the corner box shows for 6 s: stills), a wrong code,
           the right one: a token; auth with it on a new TCP connection, which stays for the rest
  T_COST   while Samus walks: 10 s of 5 Hz small reads (the baseline), then 30 s of 5 Hz strided reads of the
           minimap grid's fog byte (650 x 300 cells, 72 apart, from grid+0x118+8) as 3 entries of
           limits.max_strided_count in one read, each with if_changed = its last hash: frame_cost_ns, unchanged
           share, bytes; then 15 s of the same grid in chunks of limits.strided_hint_count cells, one read per chunk
           on consecutive frames. A TCP connection opened at
           T_COST without auth must be closed after 10 s with error unauthorized
  T_HELD   pause by request: the strided bytes against the same bytes read as plain ranges (14 MB in 1 MiB reads,
           every one in the held frame), twice unchanged; pair_begin while held (the code under PAUSE for 6 s:
           stills), pair over Unix; resume; unpair that token
  T_LOCK   five wrong codes: locked, also for pair_begin
  T_READER today's dread-reader.py --source hook on the Unix socket for 15 s (with --reader): valid frames
  T_END    unpair the TCP token: its session closes; pairs lists none of ours
Metroid Dread 2.1.0 offsets: the game [[main+0x1CBA088]], its minimap grid [game+0x2228]."""
import argparse, base64, glob, json, os, re, socket, statistics, struct, subprocess, sys, threading, time

OUT = os.environ.get("OUT", ".")
T = {k: float(os.environ.get(k, d)) for k, d in
     (("T_PAIR", "5"), ("T_COST", "50"), ("T_HELD", "108"), ("T_LOCK", "125"), ("T_READER", "129"), ("T_END", "149"))}
PORT = int(os.environ.get("TCP_PORT", "47213"))
LOG = open(os.path.join(OUT, "side.jsonl"), "a")
COLS, ROWS, STRIDE, CELL_BASE = 650, 300, 0x48, 0x118
NCELL = COLS * ROWS


def log(*a):
    print("%.3f" % time.monotonic(), *a, flush=True)


results = []


def check(ok, what):
    results.append((bool(ok), what))
    log("PASS" if ok else "FAIL", what)


def unix_connect(wait_s=240):
    end = time.monotonic() + wait_s
    pat = os.environ.get("SOCK") or os.path.join(os.environ["XDG_RUNTIME_DIR"], "SwitchRecomp", "*.sock")
    while True:
        for p in glob.glob(pat):
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            try:
                s.connect(p)
                return s, p
            except OSError:
                s.close()
        if time.monotonic() > end:
            raise SystemExit("no socket")
        time.sleep(0.5)


def tcp_connect():
    s = socket.create_connection(("127.0.0.1", PORT), timeout=10)
    s.settimeout(None)
    return s


class Conn:
    def __init__(self, s, name):
        self.s, self.name, self.buf, self.lock, self.next_id = s, name, b"", threading.Lock(), 1000
        self.answers, self.events, self.alive = {}, [], True
        self.cv = threading.Condition()
        threading.Thread(target=self.reader, daemon=True).start()

    def send(self, obj):
        b = json.dumps(obj, separators=(",", ":")).encode()
        with self.lock:
            self.s.sendall(struct.pack("<I", len(b)) + b)

    def reader(self):
        while True:
            try:
                c = self.s.recv(1 << 20)
            except OSError:
                c = b""
            if not c:
                with self.cv:
                    self.alive = False
                    self.cv.notify_all()
                return
            self.buf += c
            while len(self.buf) >= 4 and len(self.buf) >= 4 + struct.unpack_from("<I", self.buf)[0]:
                n = struct.unpack_from("<I", self.buf)[0]
                m, self.buf = json.loads(self.buf[4:4 + n]), self.buf[4 + n:]
                if m.get("type") != "read":
                    LOG.write(json.dumps({"t": time.monotonic(), "conn": self.name, "m": m}) + "\n"); LOG.flush()
                with self.cv:
                    if m.get("type") in ("event", "hello") or m.get("id") is None:
                        self.events.append(m)
                    else:
                        self.answers[m["id"]] = m
                    self.cv.notify_all()

    def ask(self, obj, timeout=5.0, quiet=False):
        with self.cv:
            self.next_id += 1
            i = self.next_id
        self.send(dict(obj, id=i))
        end = time.monotonic() + timeout
        with self.cv:
            while i not in self.answers and time.monotonic() < end and self.alive:
                self.cv.wait(0.05)
            a = self.answers.pop(i, None)
        if not quiet:
            log(self.name, "ask", json.dumps(obj)[:200], "->", json.dumps(a)[:300] if a else None)
        return a

    def hello(self, timeout=10):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            h = next((e for e in self.events if e.get("type") == "hello"), None)
            if h:
                return h
            time.sleep(0.05)
        return None

    def read(self, ranges, quiet=True):
        a = self.ask({"type": "read", "ranges": ranges}, quiet=quiet)
        return [base64.b64decode(r["data"]) if r.get("ok") else None for r in a["results"]] if a else None


def u64(b):
    return struct.unpack("<Q", b)[0] if b else 0


def code_from_stdout(after_bytes):
    """the newest test pairing code the module printed (a -DCHK_SOCKET_TEST build) after offset after_bytes"""
    end = time.monotonic() + 5
    while time.monotonic() < end:
        with open(os.path.join(OUT, "stdout.txt"), "rb") as f:
            f.seek(after_bytes)
            codes = re.findall(rb"TEST pairing code (\d{6})", f.read())
        if codes:
            return codes[-1].decode()
        time.sleep(0.1)
    return None


def stdout_size():
    try:
        return os.path.getsize(os.path.join(OUT, "stdout.txt"))
    except OSError:
        return 0


def wrong(code):
    return "%06d" % ((int(code) + 1) % 1000000)


def pct(v, p):
    v = sorted(v)
    return v[min(len(v) - 1, int(len(v) * p))] if v else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--reader", help="dread-reader.py to run on the Unix socket at T_READER")
    ap.add_argument("--set", help="the harness's game set (the game folder's name), for the reader's --pid/--log")
    args = ap.parse_args()
    us, sock_path = unix_connect()
    u = Conn(us, "unix")
    h = u.hello()
    check(h and h.get("proto") == 0 and h.get("proto_minor") == 3 and h.get("auth_required") is False and h["runtime"]["abi"] == 3
          and all(c in h["caps"] for c in ("read", "pause", "tcp", "pairing", "strided")),
          f"Unix hello: proto {h and h.get('proto')}, proto_minor {h and h.get('proto_minor')}, auth_required {h and h.get('auth_required')}, abi {h and h['runtime']['abi']}, caps {h and h['caps']}, limits {h and h['limits']}")
    main_base = next(m["base"] for m in h["modules"] if m["name"] == "main")
    hint, mcount = h["limits"].get("strided_hint_count"), h["limits"].get("max_strided_count")
    check(hint == 65000 and mcount == 65000, f"limits.strided_hint_count {hint}, max_strided_count {mcount}")
    while True:   # the game runs once a read answers
        r = u.ask({"type": "read", "ranges": [[main_base + 0x1CBA088, 8]]}, timeout=60, quiet=True)
        if r and r.get("results") and r["results"][0].get("ok"):
            break
    t0 = time.monotonic()
    log("first frame answer; schedule starts")

    def until(t):
        while time.monotonic() - t0 < (T[t] if isinstance(t, str) else t):
            time.sleep(0.05)

    def grid():
        g = u64(u.read([[main_base + 0x1CBA088, 8]])[0])
        game = u64(u.read([[g, 8]])[0]) if g else 0
        return u64(u.read([[game + 0x2228, 8]])[0]) if game else 0

    until(3)
    t = Conn(tcp_connect(), "tcp0")
    th = t.hello()
    check(th and th.get("auth_required") is True and th.get("proto_minor") == 3, f"TCP hello: auth_required {th and th.get('auth_required')}")
    a = t.ask({"type": "read", "ranges": [[main_base, 8]]})
    check(a and a.get("code") == "unauthorized", f"TCP read before auth: {a}")
    time.sleep(1.0)
    check(not any(e.get("type") == "event" for e in t.events), f"TCP before auth: no events ({len(t.events)} messages: {[e.get('type') for e in t.events]})")

    until("T_PAIR")
    at = stdout_size()
    a = t.ask({"type": "pair_begin", "client": "aka sidecar", "note": "cert 0123456789abcdef"})
    check(a and a.get("ok") and a.get("expires_in") == 120, f"pair_begin over TCP before auth: {a}")
    code = code_from_stdout(at)
    check(code is not None, f"the code (test print): {'found' if code else None}")
    log("CORNER BOX SHOWS from", time.monotonic() - t0)
    time.sleep(6.0)   # stills every 2 s
    a = t.ask({"type": "pair", "code": wrong(code or "000000"), "client": "aka sidecar"})
    check(a and a.get("code") == "bad_code" and a.get("tries_left") == 4, f"a wrong code: {a}")
    a = t.ask({"type": "pair", "code": code or "", "client": "aka sidecar"})
    token, token_id = (a or {}).get("token"), (a or {}).get("token_id")
    check(a and a.get("ok") and token and len(token) == 43 and token_id, f"the right code: ok, token_id {token_id}")
    log("CORNER BOX CLEARED at", time.monotonic() - t0)
    time.sleep(0.5)
    check(any(e.get("name") == "paused" and e.get("cause") == "connect" for e in t.events), "after pair: the connect events arrive on TCP")
    t.s.close()
    t = Conn(tcp_connect(), "tcp")
    t.hello()
    a = t.ask({"type": "auth", "token": token})
    check(a and a.get("ok") and a.get("token_id") == token_id, f"auth with the token on a new TCP connection: {a}")
    a = u.ask({"type": "pairs"})
    check(a and a.get("ok") and any(p.get("token_id") == token_id and p.get("client") == "aka sidecar" for p in a.get("pairs", [])), f"pairs over Unix lists it: {a}")

    until("T_COST")
    idle = Conn(tcp_connect(), "tcp-idle"); idle_t = time.monotonic()
    gr = grid()
    check(gr != 0, f"the minimap grid at {gr:#x}")
    fog = gr + CELL_BASE + 8
    base_cost, base_t = [], time.monotonic()
    while time.monotonic() - base_t < 10:   # baseline: what a small read costs the frame
        a = t.ask({"type": "read", "ranges": [[gr + 0xD63D78, 8], [main_base + 0x1CBA088, 8]]}, quiet=True)
        if a and "frame_cost_ns" in a:
            base_cost.append(a["frame_cost_ns"])
        time.sleep(0.2)
    cost, unchanged, changed, nbytes, last, sizes, frames = [], 0, 0, 0, {}, [], []
    st = time.monotonic()
    while time.monotonic() - st < 30:   # 5 Hz strided fog reads of the whole grid: 3 entries in one read
        es = []
        for s0 in range(0, NCELL, mcount):
            e = {"addr": fog + s0 * STRIDE, "elem": 1, "count": min(mcount, NCELL - s0), "stride": STRIDE}
            if s0 in last:
                e["if_changed"] = last[s0]
            es.append((s0, e))
        a = t.ask({"type": "read", "ranges": [[gr + 0xD63D78, 8]], "strided": [e for _, e in es]}, quiet=True)
        if a and a.get("strided") and all(x.get("ok") for x in a["strided"]):
            cost.append(a["frame_cost_ns"]); frames.append(a["frame"])
            for (s0, e), x in zip(es, a["strided"]):
                if x.get("unchanged"):
                    unchanged += 1
                else:
                    changed += 1
                    d = base64.b64decode(x["data"]); nbytes += len(d); sizes.append(len(x["data"]))
                    if len(d) != e["count"]:
                        check(False, f"strided data length {len(d)}")
                last[s0] = x["hash"]
        time.sleep(0.2)
    n = len(cost)
    log(f"COST baseline small reads: n {len(base_cost)} median {statistics.median(base_cost)/1e3 if base_cost else 0:.1f} us p95 {pct(base_cost, .95)/1e3:.1f} max {max(base_cost or [0])/1e3:.1f}")
    log(f"COST strided fog 5 Hz: n {n} median {statistics.median(cost)/1e3 if cost else 0:.1f} us p95 {pct(cost, .95)/1e3:.1f} us max {max(cost or [0])/1e3:.1f} us; "
        f"changed {changed}, unchanged {unchanged}; data {nbytes} bytes in 30 s ({nbytes/30/1024:.1f} KiB/s raw, base64 {sum(sizes)/30/1024:.1f} KiB/s)")
    json.dump({"baseline_ns": base_cost, "strided_ns": cost, "frames": frames, "changed": changed, "unchanged": unchanged, "bytes": nbytes},
              open(os.path.join(OUT, "cost.json"), "w"))
    check(n >= 100, f"strided reads answered at 5 Hz for 30 s: {n}")
    check(cost and statistics.median(cost) < 1_000_000, f"frame_cost_ns of a strided fog read: median {statistics.median(cost) if cost else None} ns (< 1 ms)")
    check(unchanged > 0, f"unchanged answers: {unchanged} of {n}")
    ccost, chash, cframes, cst = [], {}, [], time.monotonic()
    while time.monotonic() - cst < 15:   # the grid in chunks of the hint, one read per chunk (consecutive frames)
        fr = []
        for s0 in range(0, NCELL, hint or NCELL):
            e = {"addr": fog + s0 * STRIDE, "elem": 1, "count": min(hint or NCELL, NCELL - s0), "stride": STRIDE}
            if s0 in chash:
                e["if_changed"] = chash[s0]
            a = t.ask({"type": "read", "strided": [e]}, quiet=True)
            if a and a.get("strided") and a["strided"][0].get("ok"):
                ccost.append(a["frame_cost_ns"]); chash[s0] = a["strided"][0]["hash"]; fr.append(a["frame"])
        cframes.append(fr)
        time.sleep(0.2)
    log(f"COST strided fog in chunks of {hint}: n {len(ccost)} median {statistics.median(ccost)/1e3 if ccost else 0:.1f} us p90 {pct(ccost, .9)/1e3:.1f} us "
        f"p95 {pct(ccost, .95)/1e3:.1f} us max {max(ccost or [0])/1e3:.1f} us; frames per pass e.g. {cframes[:3]}")
    cj = json.load(open(os.path.join(OUT, "cost.json"))); cj["chunk_ns"] = ccost; cj["chunk_frames"] = cframes
    json.dump(cj, open(os.path.join(OUT, "cost.json"), "w"))
    check(len(ccost) >= 150 and pct(ccost, .5) < 1_000_000, f"chunked strided reads: {len(ccost)}, median {pct(ccost, .5)} ns")
    errs = [e for e in idle.events if e.get("type") == "error"]
    check(not idle.alive and errs and errs[0].get("code") == "unauthorized", f"a TCP connection without auth, opened {time.monotonic() - idle_t:.0f} s ago: closed ({not idle.alive}), error {errs[:1]}")

    until("T_HELD")
    p = u.ask({"type": "pause", "page": "map"})
    check(p and p.get("paused") is True, f"pause by request: {p}")
    time.sleep(0.5)
    gr = grid()
    es = [{"addr": gr + CELL_BASE + 8 + s0 * STRIDE, "elem": 1, "count": min(mcount, NCELL - s0), "stride": STRIDE} for s0 in range(0, NCELL, mcount)]
    a1 = t.ask({"type": "read", "strided": es}, quiet=True)
    plain, frames_seen = bytearray(), set()
    span = NCELL * STRIDE
    for off in range(0, span, 1 << 20):
        a = u.ask({"type": "read", "ranges": [[gr + CELL_BASE + off, min(1 << 20, span - off)]]}, quiet=True)
        frames_seen.add(a["frame"]); plain += base64.b64decode(a["results"][0]["data"])
    sl = a1["strided"] if a1 else []
    d1 = b"".join(base64.b64decode(x.get("data", "")) for x in sl)
    check(len(frames_seen) == 1 and a1 and a1["frame"] in frames_seen, f"held: one frame for all reads ({frames_seen}, strided {a1 and a1['frame']})")
    check(d1 == bytes(plain[8::STRIDE]) and len(d1) == NCELL, f"strided bytes equal the plain reads' [8::72] ({len(d1)} bytes, {sum(1 for b in d1 if b)} non-zero)")
    a2 = t.ask({"type": "read", "strided": [dict(e, if_changed=x.get("hash")) for e, x in zip(es, sl)]}, quiet=True)
    check(a2 and len(a2["strided"]) == 3 and all(x.get("unchanged") is True for x in a2["strided"]), f"held, if_changed = the hashes: unchanged ({a2 and a2['strided']})")
    a3 = t.ask({"type": "read", "strided": [dict(es[0], count=NCELL)]}, quiet=True)
    check(a3 and a3.get("code") == "too_large", f"the whole grid in one entry: {a3}")
    at = stdout_size()
    a = u.ask({"type": "pair_begin", "client": "held test"})
    code = code_from_stdout(at)
    check(a and a.get("ok") and code, f"pair_begin while held: {a}")
    log("CODE UNDER PAUSE from", time.monotonic() - t0)
    time.sleep(6.0)
    a = u.ask({"type": "pair", "code": code or ""})
    check(a and a.get("ok") and a.get("token"), f"pair over Unix while held: token_id {a and a.get('token_id')}")
    log("CODE UNDER PAUSE cleared at", time.monotonic() - t0)
    time.sleep(2.0)
    tid2 = (a or {}).get("token_id")
    p = u.ask({"type": "resume"})
    check(p and p.get("paused") is False, f"resume: {p}")
    if tid2:
        a = u.ask({"type": "unpair", "token_id": tid2})
        check(a and a.get("ok"), f"unpair the held test's token: {a}")

    until("T_LOCK")
    a = u.ask({"type": "pair_begin", "client": "lock test"})
    at_codes = [u.ask({"type": "pair", "code": "000000" if k % 2 else "999999"}) for k in range(6)]
    codes = [x.get("code") for x in at_codes if x]
    a = u.ask({"type": "pair_begin"})
    tl = [x.get("tries_left") for x in at_codes if x]
    check(codes[:5] == ["bad_code"] * 5 and tl[:5] == [4, 3, 2, 1, 0] and at_codes[4].get("retry_in") == 60 and codes[5] == "locked"
          and 59 <= at_codes[5].get("retry_in", 0) <= 60 and a and a.get("code") == "locked" and 59 <= a.get("retry_in", 0) <= 60,
          f"five wrong codes lock pairing: {codes}, tries_left {tl}, retry_in {[x.get('retry_in') for x in at_codes]}, then pair_begin: {a}")

    if args.reader:
        until("T_READER")
        pid = None
        if args.set:
            gdir = os.path.realpath(os.path.join(os.path.dirname(os.path.dirname(OUT)), "games", args.set))
            for p in glob.glob("/proc/[0-9]*/cwd"):
                try:
                    if os.path.realpath(p) == gdir and "Metroid" in open(p[:-3] + "comm").read() + os.readlink(p[:-3] + "exe"):
                        pid = int(p.split("/")[2])
                except OSError:
                    pass
        rd = os.path.join(OUT, "reader"); os.makedirs(os.path.join(rd, "assets", "fog"), mode=0o700, exist_ok=True); os.chmod(rd, 0o700)
        msock = os.path.join(rd, "map.sock")
        cmd = [sys.executable, args.reader, "--source", "hook", "--hook-socket", sock_path, "--assets", os.path.join(rd, "assets"),
               "--sock", msock, "--timing"] + (["--pid", str(pid), "--log", os.path.join(gdir, "Metroid Dread.log")] if pid else [])
        log("reader:", " ".join(cmd))
        rp = subprocess.Popen(cmd, stdout=open(os.path.join(rd, "reader.log"), "w"), stderr=subprocess.STDOUT)
        lines, valid, fogs = [], 0, set()
        try:
            end = time.monotonic() + 20
            while not os.path.exists(msock) and time.monotonic() < end:
                time.sleep(0.2)
            c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM); c.connect(msock); c.settimeout(1.0)
            buf, end = b"", time.monotonic() + 15
            while time.monotonic() < end:
                try:
                    chunk = c.recv(1 << 16)
                except socket.timeout:
                    continue
                if not chunk:
                    break
                buf += chunk
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    f = json.loads(line); lines.append(f)
                    if f.get("valid"):
                        valid += 1
                        if f.get("fog_rev"):
                            fogs.add(f["fog_rev"])
            c.close()
        finally:
            rp.terminate()
            try:
                rp.wait(5)
            except subprocess.TimeoutExpired:
                rp.kill()
        last = lines[-1] if lines else {}
        log("reader: last line keys", sorted(last.keys()))
        check(valid >= 100 and fogs, f"today's dread-reader.py over the Unix socket: {len(lines)} lines in 15 s, {valid} valid, fog revisions {sorted(fogs)[:3]}, area {last.get('area')}")

    until("T_END")
    a = u.ask({"type": "unpair", "token_id": token_id})
    check(a and a.get("ok"), f"unpair the TCP token: {a}")
    time.sleep(1.0)
    check(not t.alive, "its TCP session closed")
    a = u.ask({"type": "pairs"})
    check(a and a.get("ok") and not any(p.get("client") in ("aka sidecar", "held test") for p in a.get("pairs", [])), f"pairs after: {a}")
    u.s.close()
    ok = sum(1 for r in results if r[0])
    print(f"SIDECAR {ok}/{len(results)} passed", flush=True)
    for r in results:
        if not r[0]:
            print("FAILED:", r[1], flush=True)


if __name__ == "__main__":
    main()
