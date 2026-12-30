#!/usr/bin/env python3
"""Tests netplay's menu: the host's and the joiner's screens and the ways they end.

    python netplay_menu_test.py <game executable> <output folder> [case ...] [--frames=<n>] [--old=<game executable>]

It starts two instances the way the menu does (GCN_NETPLAY_START), with hidden windows, and
reads their logs. Each case gets a folder with both logs and pictures of the screens
(GCN_NETPLAY_SHOT). GCN_NETPLAY_LOOPBACK keeps every socket on 127.0.0.1, and the router asked is
fake_router.py's. The build must allow netplay over the network (GCN_NETPLAY_ONLINE=ON), or the
menu is not there. --old= names a build with netplay protocol 6, for the cases that join it with
this one. --host=<argument> and --join=<argument> (repeatable) give one side of the case in-match an
argument, such as --host=--set=<key>=<value>. Run it in the game project's folder. Exit code 0 when every case passes.
"""
import os
import re
import select
import socket
import subprocess
import sys
import threading
import time

import fake_router

CODE = re.compile(r"give player 2 this code:\s+(\S+)")


DIGITS = "23456789ABCDEFGHJKMNPQRSTUVWXYZ"
SECRET = 12  # digits (kSecretDigits)


def make_code(prefix, ip, port, secret):
    """The code as runtime/netplay.cpp makes it (make_code)."""
    v = int.from_bytes(socket.inet_aton(ip), "big")
    n = 7 if port == 7000 else 10
    v = v if port == 7000 else v << 16 | port
    d = [v // 31 ** (n - 1 - i) % 31 for i in range(n)] + secret
    total = sum((i + 1) * x for i, x in enumerate(d))
    d.append(next(c for c in range(31) if (total + (len(d) + 1) * c - len(d)) % 31 == 0))
    chars = "".join(DIGITS[x] for x in d)
    return "-".join([prefix] + [chars[i:i + 4] for i in range(0, len(chars), 4)])


def secret_of(code):
    return [DIGITS.index(c) for c in code.partition("-")[2].replace("-", "")][-SECRET - 1:-1]


def port_is_free(port):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.bind(("127.0.0.1", port))
        return True
    except OSError:
        return False
    finally:
        s.close()


class Relay:
    """Between a joiner and the host on `port`, without the joiner's packets of the types in `drop`."""

    def __init__(self, port, drop):
        self.front = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.front.bind(("127.0.0.1", 0))
        self.back = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.back.bind(("127.0.0.1", 0))
        self.port, self.host, self.drop = self.front.getsockname()[1], ("127.0.0.1", port), drop
        threading.Thread(target=self._run, daemon=True).start()

    def _run(self):
        joiner = None
        while True:
            for s in select.select([self.front, self.back], [], [])[0]:
                try:
                    data, addr = s.recvfrom(65535)
                except ConnectionResetError:
                    continue
                if s is self.back:
                    self.front.sendto(data, joiner)
                    continue
                joiner = addr
                if len(data) < 5 or data[4] not in self.drop:
                    self.back.sendto(data, self.host)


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
    old = next((os.path.abspath(a[6:]) for a in sys.argv if a.startswith("--old=")), None)
    exe, out = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    _, ssdp, pmp = fake_router.start()
    router = {"GCN_PORTMAP_SSDP": f"127.0.0.1:{ssdp}", "GCN_PORTMAP_GATEWAY": f"127.0.0.1:{pmp}"}
    fails = []

    def expect(ok, what):
        print(("  ok: " if ok else "  FAILED: ") + what)
        if not ok:
            fails.append(what)

    def case(name, text, host_env=None, join_env=None, host_args=(), join_args=(), body=None, port=47000, start=None,
             host_exe=exe, join_exe=exe, **router_state):
        if names and name not in names:
            return
        print(f"{name}: {text}")
        fake_router.STATE.reset(**router_state)
        folder = os.path.join(out, name)
        sides = []
        try:
            host = Side(host_exe, folder, "host", start or f"host:{port}", dict(router, **(host_env or {})), ["--fast", *host_args])
            sides.append(host)

            def joiner(code, env=None):
                s = Side(join_exe, folder, "join", "join:" + code, join_env or {} if env is None else env,
                         ["--fast", "--netplay-pad=2", *join_args])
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
        j = joiner(code[:-1] + DIGITS[(DIGITS.index(code[-1]) + 1) % len(DIGITS)])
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
        code = make_code("", "203.0.113.7", 47000, [7, 1, 8, 2, 8, 1, 8, 2, 8, 4, 5, 9])[1:]  # with another session's secret
        j = joiner(code)
        time.sleep(6)
        for s in (host, j):
            text = s.log + s.record()
            expect(not re.search(r"203\.0\.113|" + code[:4] + r"|-[2-9A-HJ-NP-Z]{4}-[2-9A-HJ-NP-Z]{4}-", text), f"{s.name}: no address and no code in the log")
    case("private", "the log holds no address and no code", dict(GCN_NETPLAY_PRIVATE_LOG="1"), dict(GCN_NETPLAY_PRIVATE_LOG="1"), body=private)

    def differs(host, joiner):
        j = joiner(code_of(host))
        expect(j.wait_for(r"the host refused: A setting that both players must share differs: GCN_CPU_SCALE\. This PC has 1\.5", 60) is not None,
               "the joiner is told why, with its own value")
        expect(host.wait_for(r"refused the player on this PC: A setting .* differs: GCN_CPU_SCALE\. This PC has nothing", 10) is not None,
               "the host is told too")
        expect("1.5" not in host.log, "the host is not told the joiner's")
        expect(j.exit_code(20) == 0, "Quit ends it")
        expect(host.p.poll() is None, "the host still waits")
    case("differs", "the two differ in something they must share", None, dict(GCN_NETPLAY_PRESS="quit", GCN_CPU_SCALE="1.5"), body=differs)

    # Two versions. The reason crosses the network as a number, and each side says it in its own words.
    def versions(joiner_says, host_says, then=None):
        def body(host, joiner):
            code = code_of(host)
            j = joiner(code)
            expect(j.wait_for(r"the host refused: .*" + joiner_says, 60) is not None, "the joiner is told: " + joiner_says)
            expect(host.wait_for(host_says, 10) is not None, "the host is told: " + host_says)
            time.sleep(2)  # for the pictures
            expect("evil" not in j.log, "the joiner's log has no text that the host made up")
            expect(host.p.poll() is None, "the host still waits")
            j.stop()
            if then is not None:
                k = joiner(code, then)
                expect(k.wait_for(r"both loaded the same state", 120) is not None, "the friend with the update joins with the same code")
        return body
    test = "GCN_NETPLAY_TEST_VERSION"
    new = {test: "v0.0.10 (commit 1111111, test)"}
    case("version", "the joiner has an older version, then the same", new, {test: "v0.0.9 (commit 2222222, test)"},
         body=versions(r"Your version is older: you have v0\.0\.9, and your friend has v0\.0\.10",
                       r"Your friend's version is older: you have v0\.0\.10, and your friend has v0\.0\.9", new))
    case("version-host", "the host has an older version", {test: "v0.0.9"}, new,
         body=versions(r"Your friend's version is older: you have v0\.0\.10", r"Your version is older: you have v0\.0\.9"))
    case("version-name", "a host with a name that is no version", {test: "Get the fix at evil.example/fix"}, {test: "test-1 (commit 3)"},
         body=versions(r'Your versions differ\. You have test-1 \(commit 3\)\. Your friend\'s game gives this version: "unknown"',
                       r'Your friend\'s game gives this version: "test-1 \(commit 3\)"'))
    protocol = "GCN_NETPLAY_TEST_PROTOCOL"
    case("protocol", "the joiner has a newer protocol", None, {protocol: "8"},
         body=versions("Your friend's version is older than yours", "speaks protocol 8, this side 7"))
    case("protocol-host", "the host has a newer protocol", {protocol: "8"}, None,
         body=versions("Your version is older than your friend's", "speaks protocol 7, this side 8"))
    if old:
        case("old-joiner", "a joiner of protocol 6", join_exe=old,
             body=versions("your version is older than the host's", "speaks protocol 6, this side 7"))
        def old_host(host, joiner):
            j = joiner(code_of(host))
            expect(j.wait_for(r"the host refused: Your friend's version is older than yours", 60) is not None, "the joiner is told")
            expect("speak different" not in j.log, "in its own words")
        case("old-host", "a host of protocol 6", host_exe=old, body=old_host)

    # The code is hidden until the host asks for it: for the pictures.
    def shown(host, joiner):
        code_of(host)
        time.sleep(3)
        expect(host.p.poll() is None, "it goes on waiting")
    case("show", "the host shows the code", dict(GCN_NETPLAY_PRESS="show"), body=shown)

    def check_again(host, joiner):
        expect(host.wait_for(r"did not forward the port", 60) is not None, "the port is closed")
        fake_router.STATE.reset()
        expect(host.wait_for(CODE, 60) is not None, "Check again finds the port open, and makes a code")
        expect("cannot listen" not in host.log, "the port was free")
    case("check-again", "the player turns UPnP on, then Check again", dict(GCN_NETPLAY_PRESS="check"), body=check_again, upnp=False, natpmp=False)

    # Pictures of the menu: the Online page with the invite of another version, and each page in a match.
    def pictures(side, name):
        folder = os.path.join(side.folder, name)
        return len(os.listdir(folder)) if os.path.isdir(folder) else 0
    def page(host, joiner):
        expect(host.exit_code(120) == 0 and pictures(host, "menu") > 0, "there are pictures of the menu")
    invite = "Hello\\n1. Get exactly this version: v0.0.11 (commit 4)\\n   " + make_code("GC", "203.0.113.7", 7000, [7, 1, 8, 2, 8, 1, 8, 2, 8, 4, 5, 9])[3:]
    case("page", "the Online page", {"GCN_MENU_OPEN": "60:Game", "GCN_MENU_SHOT": os.path.join(out, "page", "menu"),
                                     "GCN_NETPLAY_PASTE": invite, **new}, body=page, start="alone")
    case("page-ask", "its question", {"GCN_MENU_OPEN": "60:Online", "GCN_MENU_SHOT": os.path.join(out, "page-ask", "menu"),
                                      "GCN_NETPLAY_PASTE": invite, "GCN_NETPLAY_PRESS": "ask-join", **new}, body=page, start="alone")
    def in_match(host, joiner):
        j = joiner(code_of(host))
        expect(j.exit_code(180) == 0 and pictures(j, "menu") > 3, "there are pictures of the joiner's menu")
        expect(host.wait_for(r"the other player left the session", 30) is not None, "the host is told")
    case("in-match", "the menu in a match", None, {"GCN_MENU_OPEN": "300:Game", "GCN_MENU_SHOT": os.path.join(out, "in-match", "menu")},
         host_args=[a[7:] for a in sys.argv if a.startswith("--host=")], join_args=[a[7:] for a in sys.argv if a.startswith("--join=")],
         body=in_match)

    case("page-end", "each page's end", {"GCN_MENU_OPEN": "60:Game", "GCN_MENU_SHOT": os.path.join(out, "page-end", "menu"),
                                         "GCN_MENU_SCROLL": "9000"}, body=page, start="alone")
    for ask, scroll in ("Reset", "900"), ("Quit", "2650"):
        name = "in-match-" + ask.lower()
        case(name, f"the question of {ask} in a match, and each page further down", None,
             {"GCN_MENU_OPEN": "300:Game", "GCN_MENU_SHOT": os.path.join(out, name, "menu"), "GCN_MENU_ASK": ask, "GCN_MENU_SCROLL": scroll},
             body=lambda host, joiner: expect(joiner(code_of(host)).exit_code(180) == 0, "the pictures are there"))

    # A session that failed or ended answers nobody, though its screen is still there.
    def closed(host, joiner):
        code = code_of(host)
        expect(not port_is_free(47000), "a waiting host has the port")
        expect(host.wait_for(r"nobody joined in 5 s", 30) is not None, "the host stops waiting")
        time.sleep(1)
        expect(host.p.poll() is None, "its screen says so")
        expect(port_is_free(47000), "the port is closed")
        expect(not fake_router.STATE.mappings, "the router's mapping is gone")
        j = joiner(code)
        expect(j.wait_for(r"no answer from ", 60) is not None, "a friend who comes now gets no answer")
        expect("sending the session" not in host.log, "and the host sent nothing")
    case("closed", "nobody joins in time", dict(GCN_NETPLAY_WAIT="5"), dict(GCN_NETPLAY_WAIT="4"), body=closed)

    def ended(host, joiner):
        j = joiner(code_of(host))
        expect(j.exit_code(150) == 0, "the joiner leaves the match")
        expect(host.wait_for(r"the other player left the session", 30) is not None, "the host is told")
        time.sleep(1)
        expect(host.p.poll() is None, "its end screen is there")
        expect(port_is_free(47000), "the port is closed")
        expect(not fake_router.STATE.mappings, "the router's mapping is gone")
    case("ended", "a match that is over", None, dict(GCN_EXIT_AT_FRAME="300"), body=ended)

    # A joiner that stops in the middle of the handshake does not hold the host.
    def stops(drop, why):
        def body(host, joiner):
            code = code_of(host)
            relay = Relay(47000, drop)
            j = joiner(make_code(code.partition("-")[0], "203.0.113.7", relay.port, secret_of(code)))
            expect(host.wait_for(r"player 2 joined", 60) is not None, "it is ready")
            t0 = time.time()
            expect(host.wait_for(why, 20) is not None, f"the host drops it ({time.time() - t0:.0f} s)")
            expect(j.wait_for(r"the other player left the session", 10) is not None, "which is told")
            j.stop()  # it still writes its record, and the next one has the same files
            k = joiner(code)
            expect(k.wait_for(r"both loaded the same state", 120) is not None, "the next one plays")
        return body
    case("no-start", "a joiner that never confirms the start", body=stops({12}, "did not confirm the start in 10 s"))
    case("no-pong", "a joiner that answers no ping", body=stops({10}, "answered no ping in 3 s"))

    # The next start closes the port that a crash left open, whatever the player starts.
    def crash(host, joiner):
        code_of(host)
        host.stop()
        expect(fake_router.STATE.mappings, "a crash leaves the router's mapping")
        later = Side(exe, host.folder, "later", "alone", router, ["--fast"])
        try:
            expect(later.wait_for(r"no longer forwards UDP port 47000", 60) is not None, "the next start takes it back")
            expect(not fake_router.STATE.mappings, "and it is gone")
        finally:
            later.stop()
    case("crash", "a host that crashes", body=crash)

    print("FAILED" if fails else "passed")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
