#!/usr/bin/env python3
"""Tests netplay's menu: the host's and the joiner's screens and the ways they end.

    python netplay_menu_test.py <game executable> <output folder> [case ...] [--frames=<n>]

It starts two instances the way the menu does (GCN_NETPLAY_START), with hidden windows, and
reads their logs. Each case gets a folder with both logs and pictures of the screens
(GCN_NETPLAY_SHOT). GCN_NETPLAY_LOOPBACK keeps every socket on 127.0.0.1, and the router asked is
fake_router.py's. The build must allow netplay over the network (GCN_NETPLAY_ONLINE=ON), or the
menu is not there. Run it in the game project's folder. Exit code 0 when every case passes.
"""
import os
import re
import subprocess
import sys
import threading
import time

import fake_router

CODE = re.compile(r"give player 2 this code:\s+(\S+)")


def started_by(pid):
    """The processes that `pid` started again as (Windows has no exec: the new program is a child)."""
    if os.name != "nt":
        return []
    ask = "Get-CimInstance Win32_Process -Filter 'ParentProcessId=%d' | ForEach-Object { $_.ProcessId }" % pid
    out = subprocess.run(["powershell", "-NoProfile", "-Command", ask], capture_output=True, text=True).stdout
    children = [int(x) for x in out.split()]
    return children + [y for x in children for y in started_by(x)]


class Side:
    """One instance, its log read as it grows."""

    def __init__(self, exe, folder, name, start, env, args=()):
        self.name, self.folder, self.log = name, folder, ""
        os.makedirs(folder, exist_ok=True)
        if os.path.exists(os.path.join(folder, name + "-record.txt")):
            os.remove(os.path.join(folder, name + "-record.txt"))
        settings = os.path.join(folder, name + "-settings.txt")
        with open(settings, "w") as f:
            f.write("# empty: every setting at its default\n")
        full = dict(os.environ, SDL_AUDIODRIVER="dummy", GCN_NETPLAY_LOOPBACK="1", GCN_NETPLAY_START=start,
                    GCN_NETPLAY_SHOT=os.path.join(folder, name + "-shots"),
                    GCN_NETPLAY_RECORD=os.path.join(folder, name + "-record.txt"), **env)
        flags = getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0)
        self.env = env
        self.p = subprocess.Popen([exe, "--hidden", "--settings=" + settings, "--input-log=" + os.path.join(folder, name + "-inputs"),
                                   *args], env=full, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, creationflags=flags)
        self.file = open(os.path.join(folder, name + ".txt"), "w", encoding="utf-8")
        self.thread = threading.Thread(target=self._read, daemon=True)
        self.thread.start()

    def _read(self):
        for raw in self.p.stderr:
            line = raw.decode("utf-8", "replace")
            self.log += line
            self.file.write(line)
            self.file.flush()

    def wait_for(self, pattern, seconds):
        end = time.time() + seconds
        while time.time() < end:
            m = re.search(pattern, self.log)
            if m:
                return m
            if self.p.poll() is not None:
                self.thread.join(3)
                return re.search(pattern, self.log)
            time.sleep(0.1)
        return None

    def exit_code(self, seconds):
        try:
            return self.p.wait(seconds)
        except subprocess.TimeoutExpired:
            return None

    def record(self):
        """What a bug report says of the session."""
        try:
            return open(os.path.join(self.folder, self.name + "-record.txt")).read()
        except OSError:
            return ""

    def stop(self):
        again = started_by(self.p.pid) if "GCN_NETPLAY_PRESS" in self.env else []
        if self.p.poll() is None:
            self.p.kill()
            self.p.wait(10)
        for pid in again:
            try:
                os.kill(pid, 9)
            except OSError:
                pass
        self.thread.join(3)
        self.file.close()


def main():
    names = [a for a in sys.argv[3:] if not a.startswith("--")]
    frames = next((a[9:] for a in sys.argv if a.startswith("--frames=")), "900")
    exe, out = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    _, ssdp, pmp = fake_router.start()
    router = {"GCN_PORTMAP_SSDP": f"127.0.0.1:{ssdp}", "GCN_PORTMAP_GATEWAY": f"127.0.0.1:{pmp}"}
    fails = []

    def expect(ok, what):
        print(("  ok: " if ok else "  FAILED: ") + what)
        if not ok:
            fails.append(what)

    def case(name, text, host_env=None, join_env=None, join=None, body=None, port=47000, **router_state):
        if names and name not in names:
            return
        print(f"{name}: {text}")
        fake_router.STATE.reset(**router_state)
        folder = os.path.join(out, name)
        sides = []
        try:
            host = Side(exe, folder, "host", f"host:{port}", dict(router, **(host_env or {})), ["--fast"])
            sides.append(host)

            def joiner(code):
                s = Side(exe, folder, "join", "join:" + code, join_env or {}, ["--fast", "--netplay-pad=2"])
                sides.append(s)
                return s
            body(host, joiner)
        finally:
            for s in sides:
                s.stop()

    def code_of(host):
        m = host.wait_for(CODE, 60)
        expect(m is not None, "the host has a code")
        return m.group(1) if m else ""

    def play(host, joiner):
        j = joiner(code_of(host))
        expect(host.exit_code(150) == 0 and j.exit_code(20) == 0, "both played and stopped at the last frame")
        for s in (host, j):
            expect(re.search(r"\[netplay\] \d+ ticks, ([1-9]\d*) state hashes compared and equal", s.log) is not None,
                   f"{s.name}: the states were compared and equal")
            for part in ("Ping: ", "Input delay: ", "Lost packets: ", "frames/s", "How it ended: finished"):
                expect(part in s.record(), f"{s.name}: the record has '{part.strip()}'")
        expect(not fake_router.STATE.mappings, "the router's mapping is gone")

    case("play", "host and join, then play", dict(GCN_EXIT_AT_FRAME=frames), dict(GCN_EXIT_AT_FRAME=frames), body=play)

    # A match longer than the router's lease keeps the port, and the end of the match closes it.
    def lease(host, joiner):
        j = joiner(code_of(host))
        expect(host.exit_code(240) == 0 and j.exit_code(20) == 0, "both played and stopped at the last frame")
        in_play = host.log.partition("both loaded the same state")[2]
        expect(in_play.count("the router renewed the forwarding") >= 2, "the lease is renewed during the match")
        expect(fake_router.STATE.lapsed == 0, "and never ended before that")
        expect(not fake_router.STATE.mappings, "the router's mapping is gone at the end")
    long = str(int(frames) * 5)
    case("lease", "a match longer than the lease of the port", dict(GCN_EXIT_AT_FRAME=long, GCN_PORTMAP_LEASE="4"),
         dict(GCN_EXIT_AT_FRAME=long), body=lease)

    def wrong(host, joiner):
        code = code_of(host)
        digits = "23456789ABCDEFGHJKMNPQRSTUVWXYZ"
        j = joiner(code[:-1] + digits[(digits.index(code[-1]) + 1) % len(digits)])
        expect(j.wait_for(r"\[netplay\] .*(typo|check the code|Check the code)", 60) is not None, "a damaged code is refused at once")
        expect(j.exit_code(20) == 0, "Quit ends it")
        expect(host.p.poll() is None, "the host still waits")
    case("typo", "a code with a wrong character", None, dict(GCN_NETPLAY_PRESS="quit"), body=wrong)

    def leaves(host, joiner):
        j = joiner(code_of(host))
        expect(j.wait_for(r"both loaded the same state", 120) is not None, "the match starts")
        expect(j.exit_code(60) == 0, "the joiner leaves")
        expect(host.wait_for(r"the other player left the session", 30) is not None, "the host is told")
        expect(host.exit_code(20) == 0, "and its end screen's Quit works")
        expect("How it ended: finished: the other player left" in host.record(), "the record says so")
    case("leaves", "the joiner leaves during the match", dict(GCN_NETPLAY_PRESS="quit"), dict(GCN_EXIT_AT_FRAME="300"), body=leaves)

    # The program starts again in between (Try again): the port must be free, and the mapping new.
    def twice(host, joiner):
        first = code_of(host)
        j = joiner(first)
        expect(j.wait_for(r"both loaded the same state", 120) is not None, "the first match starts")
        expect(j.exit_code(60) == 0, "the joiner leaves")
        end = time.time() + 60
        while time.time() < end and len(CODE.findall(host.log)) < 2:
            time.sleep(0.2)
        codes = CODE.findall(host.log)
        expect(len(codes) == 2 and codes[1] != codes[0], "the host hosts again on the same port, with another code")
        expect("cannot listen" not in host.log, "the port was free")
        k = joiner(codes[-1])
        expect(k.wait_for(r"both loaded the same state", 120) is not None, "and the second match starts")
    case("twice", "a host that hosts again after the match", dict(GCN_NETPLAY_PRESS="again"), dict(GCN_EXIT_AT_FRAME="300"), body=twice)

    def desync(host, joiner):
        j = joiner(code_of(host))
        for s in (host, j):
            expect(s.exit_code(120) == 0 and "desync at frame" in s.log, f"{s.name}: a desync ends in the end screen")
            expect(re.search(r"How it ended: desync at frame \d+", s.record()) is not None, f"{s.name}: the record has its frame")
    case("desync", "one side's memory changes", dict(GCN_NETPLAY_PRESS="quit"),
         dict(GCN_NETPLAY_PRESS="quit", GCN_NETPLAY_DESYNC_AT="300"), body=desync)

    def nobody(host, joiner):
        expect(host.wait_for(r"did not forward the port", 60) is not None, "the host is told that the port is closed")
        expect(host.wait_for(CODE, 2) is None, "and there is no code without a public address")
        time.sleep(3)
        expect(host.p.poll() is None, "it waits for the address")
    case("no-router", "no router answers", body=nobody, upnp=False, natpmp=False)

    def behind(host, joiner):
        expect(host.wait_for(r"carrier-grade NAT", 60) is not None, "the host is told that nobody can reach it")
        time.sleep(3)
    case("behind-nat", "the router has a private address of its own", body=behind, external_ip="100.64.3.4")

    def direct(host, joiner):
        code_of(host)
        expect("no router to ask" in host.log, "no router is asked")
        expect(not fake_router.STATE.mappings, "and none has a mapping")
        time.sleep(3)
    case("direct", "a PC with a public address of its own", dict(GCN_PORTMAP_LOCAL="203.0.113.9"), body=direct)

    # What a session from the menu writes into the log on a real network: no address, no code.
    def private(host, joiner):
        expect(host.wait_for(r"the connection check: the router forwards the port", 60) is not None, "the log says what the check found")
        j = joiner("AFQS-2P3K-3GJT-6WV6-4NG")  # 203.0.113.7:47000 with another session's secret
        time.sleep(6)
        for s in (host, j):
            text = s.log + s.record()
            expect(not re.search(r"203\.0\.113|SAE6|-[2-9A-HJ-NP-Z]{4}-[2-9A-HJ-NP-Z]{4}-", text), f"{s.name}: no address and no code in the log")
    case("private", "the log holds no address and no code", dict(GCN_NETPLAY_PRIVATE_LOG="1"), dict(GCN_NETPLAY_PRIVATE_LOG="1"), body=private)

    def differs(host, joiner):
        j = joiner(code_of(host))
        expect(j.wait_for(r"the host refused: a setting both players must share differs", 60) is not None, "the joiner is told why")
        expect(j.exit_code(20) == 0, "Quit ends it")
        expect(host.p.poll() is None, "the host still waits")
    case("differs", "the two differ in something they must share", None, dict(GCN_NETPLAY_PRESS="quit", GCN_CPU_SCALE="1.5"), body=differs)

    print("FAILED" if fails else "passed")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
