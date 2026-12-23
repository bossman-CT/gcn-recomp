#!/usr/bin/env python3
"""A fake home router on 127.0.0.1, to test the runtime's port mapping (runtime/portmap.h).

    python fake_router.py <game executable>

It answers an SSDP search, serves a UPnP IGD description and its WANIPConnection control
(AddPortMapping, GetExternalIPAddress, DeletePortMapping), and answers NAT-PMP. Then it runs
`<exe> --netplay-portmap-test=<port>` in several cases, with GCN_PORTMAP_SSDP and
GCN_PORTMAP_GATEWAY pointing at itself, and checks that each mapping was made and then
removed. Other cases make the router lie: a chunk size that does not fit, dozens of
LOCATIONs, a description or control address on another host, a CR/LF or a space in the
control path, an answer from a device that is not the gateway, a private or invalid public
address, a description full of near misses, and damaged descriptions. The game must refuse
each in a few seconds and never send a request anywhere but the gateway. The last cases start
the game twice or more: after a crash, a refused removal or a late answer the next start must
take the mapping back, and only when it is still this PC's.
Everything stays on 127.0.0.1 (127.0.0.2 plays "another host"; nothing listens there): no
real router is asked anything, and no socket is open to the network. Exit code 0 when every
case passes.
"""
import glob
import http.server
import os
import random
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

EXTERNAL_IP = "203.0.113.7"
SERVICE = "urn:schemas-upnp-org:service:WANIPConnection:1"


class State:
    def __init__(self):
        self.lock = threading.Lock()
        self.reset()

    def reset(self, refuse_lease=False, chunked=False, upnp=True, natpmp=True, natpmp_port_shift=0,
              bad_chunk=None, location_host="127.0.0.1", extra_locations=0, control_url="/ctl/IPConn",
              url_base=None, external_ip=EXTERNAL_IP, natpmp_wrong_source=False, junk_kb=0, mutate=None,
              refuse_adds=(), longest_lease=None,
              late_adds=(), refuse_deletes=0):
        with self.lock:
            self.mappings = {}       # (proto, port) -> (client, lease, internal port, description)
            self.ends = {}           # the same -> when its lease ends (None: never)
            self.lapsed = 0          # mappings that ended before they were renewed or removed
            self.adds = 0            # requests for a mapping
            self.refuse_adds = refuse_adds              # refuse these of them, counted from 1
            self.longest_lease = longest_lease          # NAT-PMP grants no more than this
            self.late_adds = late_adds                  # answer these too late (counted the same), and do them
            self.refuse_deletes = refuse_deletes        # refuse so many removals
            self.log = []
            self.gets = 0            # description requests
            self.bad_chunk = bad_chunk                  # a chunk size line that does not fit
            self.location_host = location_host          # the host LOCATION names
            self.extra_locations = extra_locations      # more SSDP answers, each another LOCATION
            self.control_url = control_url
            self.url_base = url_base
            self.external_ip = external_ip
            self.natpmp_wrong_source = natpmp_wrong_source  # answer NAT-PMP from another port
            self.junk_kb = junk_kb                      # near misses before the real service
            self.mutate = mutate                        # a random generator: damage the description
            self.refuse_lease = refuse_lease
            self.chunked = chunked
            self.upnp = upnp
            self.natpmp = natpmp
            self.natpmp_port_shift = natpmp_port_shift

    # The lock is held for both.
    def note_end(self, key):
        end = self.ends.pop(key, None)
        if end is not None and time.monotonic() > end:
            self.lapsed += 1

    def add(self, key, client, lease, internal=0, description=""):
        self.note_end(key)
        self.mappings[key] = (client, lease, internal, description)
        self.ends[key] = time.monotonic() + lease if lease else None


STATE = State()


def tag(xml, name):
    a = xml.find(f"<{name}>")
    b = xml.find(f"</{name}>")
    return xml[a + len(name) + 2:b] if a >= 0 and b > a else ""


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, code, body, damage=None):
        data = body.encode()
        if damage:
            data = damage(data)
        self.send_response(code)
        self.send_header("Content-Type", "text/xml")
        if STATE.bad_chunk is not None and self.command == "GET":
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            self.wfile.write(STATE.bad_chunk + data[:100] + b"\r\n0\r\n\r\n")
        elif STATE.chunked:
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            for i in range(0, len(data), 50):
                part = data[i:i + 50]
                self.wfile.write(b"%x\r\n" % len(part) + part + b"\r\n")
            self.wfile.write(b"0\r\n\r\n")
        else:
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

    def do_GET(self):
        with STATE.lock:
            STATE.gets += 1
        if self.path != "/rootDesc.xml":
            return self.reply(404, "")
        base = f"<URLBase>{STATE.url_base}</URLBase>" if STATE.url_base else ""
        junk = "<a:controlurl:controlurl x>controlURL<" * (STATE.junk_kb * 1024 // 38)
        damage = None
        if STATE.mutate:
            rng = STATE.mutate

            def damage(data):
                data = bytearray(data)
                for _ in range(rng.randint(1, 8)):
                    kind = rng.randint(0, 2)
                    at = rng.randrange(len(data) + 1)
                    if kind == 0 and data:
                        data[min(at, len(data) - 1)] = rng.randrange(256)
                    elif kind == 1:
                        data[at:at] = rng.choice([b"\r\n", b"<", b"</", b":", b" ", b"http://127.0.0.2:1/x", b"controlURL>"])
                    else:
                        del data[at:at + rng.randint(1, 40)]
                return bytes(data)
        self.reply(200, f"""<?xml version="1.0"?>
<root xmlns="urn:schemas-upnp-org:device-1-0">{base}<!--{junk}--><device>
<deviceType>urn:schemas-upnp-org:device:InternetGatewayDevice:1</deviceType>
<deviceList><device><deviceType>urn:schemas-upnp-org:device:WANDevice:1</deviceType>
<deviceList><device><deviceType>urn:schemas-upnp-org:device:WANConnectionDevice:1</deviceType>
<serviceList><service><serviceType>{SERVICE}</serviceType><serviceId>urn:upnp-org:serviceId:WANIPConn1</serviceId>
<controlURL>{STATE.control_url}</controlURL><eventSubURL>/evt/IPConn</eventSubURL><SCPDURL>/WANIPCn.xml</SCPDURL>
</service></serviceList></device></deviceList></device></deviceList></device></root>""", damage)

    def do_POST(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", "0"))).decode()
        action = self.headers.get("SOAPAction", "").strip('"').split("#")[-1]
        if self.path != "/" + STATE.control_url.split("/", 3)[-1].lstrip("/") and self.path != STATE.control_url:
            return self.reply(404, "")
        if action == "AddPortMapping" and STATE.adds + 1 in STATE.late_adds:
            time.sleep(4)  # the game waits for 3 s
        try:
            self.act(action, body)
        except ConnectionError:
            pass  # the game did not wait for a late answer

    def act(self, action, body):
        with STATE.lock:
            STATE.log.append(("upnp", action))
            if action == "AddPortMapping":
                lease = int(tag(body, "NewLeaseDuration") or "0")
                if STATE.refuse_lease and lease != 0:
                    return self.fault(725)
                STATE.adds += 1
                if STATE.adds in STATE.refuse_adds:
                    return self.fault(501)
                key = (tag(body, "NewProtocol"), int(tag(body, "NewExternalPort")))
                STATE.add(key, tag(body, "NewInternalClient"), lease, int(tag(body, "NewInternalPort")),
                          tag(body, "NewPortMappingDescription"))
                return self.reply(200, self.envelope("AddPortMappingResponse", ""))
            if action == "GetSpecificPortMappingEntry":
                entry = STATE.mappings.get((tag(body, "NewProtocol"), int(tag(body, "NewExternalPort"))))
                if entry is None:
                    return self.fault(714)
                client, lease, internal, description = entry
                return self.reply(200, self.envelope(
                    "GetSpecificPortMappingEntryResponse",
                    f"<NewInternalPort>{internal}</NewInternalPort><NewInternalClient>{client}</NewInternalClient>"
                    f"<NewEnabled>1</NewEnabled><NewPortMappingDescription>{description}</NewPortMappingDescription>"
                    f"<NewLeaseDuration>{lease}</NewLeaseDuration>"))
            if action == "DeletePortMapping":
                key = (tag(body, "NewProtocol"), int(tag(body, "NewExternalPort")))
                if STATE.refuse_deletes:
                    STATE.refuse_deletes -= 1
                    return self.fault(501)
                STATE.note_end(key)
                if STATE.mappings.pop(key, None) is None:
                    return self.fault(714)
                return self.reply(200, self.envelope("DeletePortMappingResponse", ""))
            if action == "GetExternalIPAddress":
                return self.reply(200, self.envelope("GetExternalIPAddressResponse",
                                                     f"<NewExternalIPAddress>{STATE.external_ip}</NewExternalIPAddress>"))
        self.fault(401)

    def envelope(self, name, inner):
        return (f'<?xml version="1.0"?><s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/">'
                f'<s:Body><u:{name} xmlns:u="{SERVICE}">{inner}</u:{name}></s:Body></s:Envelope>')

    def fault(self, code):
        self.reply(500, f'<?xml version="1.0"?><s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/">'
                        f'<s:Body><s:Fault><faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring>'
                        f'<detail><UPnPError xmlns="urn:schemas-upnp-org:control-1-0"><errorCode>{code}</errorCode>'
                        f'<errorDescription>x</errorDescription></UPnPError></detail></s:Fault></s:Body></s:Envelope>')


def recv(sock, n):
    # On Windows a datagram to a closed port (the game's socket, gone after a case) makes the
    # next receive fail with a reset. Read on.
    while True:
        try:
            return sock.recvfrom(n)
        except ConnectionResetError:
            pass


def ssdp_loop(sock, http_port):
    while True:
        data, addr = recv(sock, 2048)
        if not STATE.upnp or b"M-SEARCH" not in data:
            continue
        def answer(location):
            sock.sendto(("HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=120\r\n"
                         "ST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n"
                         f"LOCATION: {location}\r\nSERVER: fake\r\n\r\n").encode(), addr)
        for i in range(STATE.extra_locations):
            answer(f"http://127.0.0.1:{http_port}/other{i}.xml")
        answer(f"http://{STATE.location_host}:{http_port}/rootDesc.xml")


def natpmp_loop(sock, other):
    while True:
        data, addr = recv(sock, 64)
        if not STATE.natpmp or len(data) < 2 or data[0] != 0:
            continue
        with STATE.lock:
            reply_sock = other if STATE.natpmp_wrong_source else sock
            if data[1] == 0:
                STATE.log.append(("natpmp", "address"))
                reply_sock.sendto(struct.pack(">BBHI", 0, 128, 0, 1) + socket.inet_aton(STATE.external_ip), addr)
            elif data[1] in (1, 2) and len(data) >= 12:
                _, op, _, internal, external, lifetime = struct.unpack(">BBHHHI", data[:12])
                proto = "UDP" if op == 1 else "TCP"
                if lifetime == 0:
                    STATE.log.append(("natpmp", "delete"))
                    STATE.note_end((proto, internal))
                    STATE.mappings.pop((proto, internal), None)
                    mapped = 0
                else:
                    STATE.log.append(("natpmp", "map"))
                    STATE.adds += 1
                    if STATE.adds in STATE.refuse_adds:
                        reply_sock.sendto(struct.pack(">BBHIHHI", 0, 128 + op, 3, 1, internal, 0, 0), addr)
                        continue
                    # A renewal names the port it has, a new mapping gets the shifted one.
                    renews = (proto, internal) in STATE.mappings
                    mapped = external + (0 if renews else STATE.natpmp_port_shift)
                    lifetime = min(lifetime, STATE.longest_lease or lifetime)
                    if not STATE.natpmp_wrong_source:
                        STATE.add((proto, internal), "127.0.0.1", lifetime)
                reply_sock.sendto(struct.pack(">BBHIHHI", 0, 128 + op, 0, 1, internal, mapped, lifetime), addr)


def start():
    """Starts the router's threads; its HTTP, SSDP and NAT-PMP ports on 127.0.0.1."""
    httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    http_port = httpd.server_address[1]
    ssdp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    ssdp.bind(("127.0.0.1", 0))
    threading.Thread(target=ssdp_loop, args=(ssdp, http_port), daemon=True).start()
    pmp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    pmp.bind(("127.0.0.1", 0))
    pmp_other = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    pmp_other.bind(("127.0.0.1", 0))
    threading.Thread(target=natpmp_loop, args=(pmp, pmp_other), daemon=True).start()
    return http_port, ssdp.getsockname()[1], pmp.getsockname()[1]


def main():
    exe = os.path.abspath(sys.argv[1])
    http_port, ssdp_port, pmp_port = start()

    up = ["AddPortMapping", "GetExternalIPAddress", "DeletePortMapping"]
    code = "give player 2 this code:  "
    none = "not mapped"
    # name, router setup, extra env, exit code (None: 0 or 2), texts expected, texts not
    # expected, router log (None: any), the most description requests
    cases = [
        ("UPnP", dict(), {}, 0, [f"mapped by UPnP: external {EXTERNAL_IP}:", code], [], up, 1),
        ("UPnP, chunked answers", dict(chunked=True), {}, 0, [f"mapped by UPnP: external {EXTERNAL_IP}:"], [], up, 1),
        ("UPnP, permanent leases only", dict(refuse_lease=True), {}, 0, ["mapped by UPnP"], [],
         ["AddPortMapping", "AddPortMapping", "GetExternalIPAddress", "DeletePortMapping"], 1),
        ("NAT-PMP when UPnP is silent", dict(upnp=False), {}, 0, [f"mapped by NAT-PMP: external {EXTERNAL_IP}:", code], [],
         ["map", "address", "delete"], 0),
        ("NAT-PMP, another external port", dict(upnp=False, natpmp_port_shift=3), {"GCN_PORTMAP_ONLY": "natpmp"}, 0,
         ["mapped by NAT-PMP"], [], ["map", "address", "delete"], 0),
        ("no router answers", dict(upnp=False, natpmp=False), {}, 2, ["not mapped: UPnP: no UPnP gateway answered"], [], [], 0),
        ("an answer that comes too late", dict(natpmp=False, late_adds=(1,), hold=3), {}, 2,
         [none, "did not answer the mapping request"], [], ["AddPortMapping", "GetSpecificPortMappingEntry", "DeletePortMapping"], 1),
        ("a removal refused once", dict(refuse_deletes=1), {}, 0, ["mapped by UPnP"], ["did not confirm"],
         up + ["DeletePortMapping"], 1),
        # The router lies.
        ("a chunk size past the end", dict(natpmp=False, bad_chunk=b"ffffffffffffffff\r\n"), {}, 2,
         [none, "description did not load"], [], [], 1),
        ("a chunk size that wraps", dict(natpmp=False, bad_chunk=b"fffffffffffffff0;x\r\n"), {}, 2, [none], [], [], 1),
        ("a chunk size larger than what came", dict(natpmp=False, bad_chunk=b"7fffff\r\n"), {}, 2, [none], [], [], 1),
        ("50 LOCATIONs", dict(natpmp=False, extra_locations=50), {}, 2, [none], [], [], 4),
        ("LOCATION on another host", dict(natpmp=False, location_host="127.0.0.2"), {}, 2,
         [none, "answers from other devices or naming another host were ignored"], [], [], 0),
        ("control address on another host", dict(natpmp=False, control_url="http://127.0.0.2:{http}/ctl/IPConn"), {}, 2,
         [none, "control address points to another host"], [], [], 1),
        ("URLBase on another host", dict(natpmp=False, url_base="http://127.0.0.2:{http}/"), {}, 2,
         [none, "points to another host (URLBase)"], [], [], 1),
        ("CR/LF in the control path", dict(natpmp=False, control_url="/ctl/IPConn\r\nX-Injected: 1"), {}, 2,
         [none, "not a plain http"], [], [], 1),
        ("a space in the control path", dict(natpmp=False, control_url="/ctl/IP Conn HTTP/1.0"), {}, 2,
         [none, "not a plain http"], [], [], 1),
        ("an answer from a device that is not the gateway", dict(), {"GCN_PORTMAP_GATEWAY": "127.0.0.2:{pmp}"}, 2,
         [none, "answers from other devices or naming another host were ignored", "no NAT-PMP answer"], [], [], 0),
        ("NAT-PMP answers from another port", dict(upnp=False, natpmp_wrong_source=True), {}, 2,
         [none, "no NAT-PMP answer"], [], ["map", "map", "map", "delete"], 0),
        ("a private public address", dict(external_ip="192.168.1.50"), {}, 0,
         ["mapped by UPnP", "Check your public address", "carrier-grade NAT"], [code], up, 1),
        ("an invalid public address", dict(external_ip="0.1.2.3"), {}, 0,
         ["mapped by UPnP", "cannot be a public address", "Check your public address"], [code], up, 1),
        ("a loopback public address", dict(upnp=False, external_ip="127.0.0.1"), {}, 0,
         ["mapped by NAT-PMP", "cannot be a public address"], [code], ["map", "address", "delete"], 0),
        ("a description full of near misses", dict(natpmp=False, junk_kb=200), {}, 0, ["mapped by UPnP", code], [], up, 1),
    ]
    # The renewal: a lease of 4 s, held for 9 s or more ("hold" is the test's own). Renewed at half
    # of it, so 5 requests or so. An "again" in the output says that a renewal failed.
    renewed = "the router renewed the forwarding"
    add, get, delete = up
    held = [
        ("UPnP renews the lease", dict(natpmp=False, hold=9), {"GCN_PORTMAP_LEASE": "4"}, 0, [renewed], ["asking again"],
         lambda log: log[:2] == [add, get] and log[-1] == delete and log.count(add) >= 4, 1),
        ("UPnP refuses a renewal twice", dict(natpmp=False, hold=7, refuse_adds=(2, 3)), {"GCN_PORTMAP_LEASE": "4"}, 0,
         ["did not renew", renewed], [], lambda log: log[-1] == delete and log.count(add) >= 5, 1),
        ("UPnP, permanent leases need none", dict(natpmp=False, hold=5, refuse_lease=True), {"GCN_PORTMAP_LEASE": "4"}, 0, [],
         [renewed, "asking again"], lambda log: log == [add, add, get, delete], 1),
        ("NAT-PMP renews the lease", dict(upnp=False, hold=9, natpmp_port_shift=3),
         {"GCN_PORTMAP_LEASE": "4", "GCN_PORTMAP_ONLY": "natpmp"}, 0, [renewed], ["asking again", "another port"],
         lambda log: log[:2] == ["map", "address"] and log[-1] == "delete" and log.count("map") >= 4, 0),
        ("NAT-PMP grants less than asked", dict(upnp=False, hold=6, longest_lease=3),
         {"GCN_PORTMAP_LEASE": "600", "GCN_PORTMAP_ONLY": "natpmp"}, 0, [renewed + " for 3 s"], ["asking again"],
         lambda log: log[-1] == "delete" and log.count("map") >= 3, 0),
        ("NAT-PMP refuses a renewal", dict(upnp=False, hold=6, refuse_adds=(2,)),
         {"GCN_PORTMAP_LEASE": "4", "GCN_PORTMAP_ONLY": "natpmp"}, 0, ["did not renew", renewed], [],
         lambda log: log[-1] == "delete" and log.count("map") >= 4, 0),
    ]
    cases += held
    rng = random.Random(7)
    for k in range(int(os.environ.get("FAKE_ROUTER_FUZZ", "25"))):
        cases.append((f"damaged description {k + 1}", dict(natpmp=False, mutate=random.Random(rng.random())), {}, None,
                      [], [], None, 1))

    def fill(v):
        return v.replace("{http}", str(http_port)).replace("{pmp}", str(pmp_port)) if isinstance(v, str) else v

    # The game notes its mappings under saves/ in the folder it runs in: here a new one.
    folder = tempfile.mkdtemp(prefix="fake_router_")

    def run(port, hold=0, **extra):
        env = dict(os.environ, GCN_PORTMAP_SSDP=f"127.0.0.1:{ssdp_port}", GCN_PORTMAP_GATEWAY=f"127.0.0.1:{pmp_port}",
                   SDL_AUDIODRIVER="dummy")
        env.update({k: fill(v) for k, v in extra.items()})
        return subprocess.Popen([exe, f"--netplay-portmap-test={port}:{hold}"], env=env, cwd=folder,
                                stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)

    def notes():
        return glob.glob(os.path.join(folder, "saves", "netplay", "router-*.txt"))

    failed = 0
    for i, (name, setup, extra, want_code, want_texts, bad_texts, want_log, max_gets) in enumerate(cases):
        setup = dict(setup)
        hold = setup.pop("hold", 0)
        STATE.reset(**{k: fill(v) for k, v in setup.items()})
        port = 40000 + i
        t0 = time.monotonic()
        r = run(port, hold, **extra)
        r.stderr = r.communicate(timeout=60)[1]
        took = time.monotonic() - t0
        with STATE.lock:
            log = [a for _, a in STATE.log]
            left = dict(STATE.mappings)
            gets = STATE.gets
            lapsed = STATE.lapsed
        problems = []
        if want_code is None:
            if r.returncode not in (0, 2):
                problems.append(f"exit code {r.returncode}: a crash?")
        elif r.returncode != want_code:
            problems.append(f"exit code {r.returncode}, not {want_code}")
        for t in want_texts:
            if t not in r.stderr:
                problems.append(f"no '{t}' in the output")
        for t in bad_texts:
            if t in r.stderr:
                problems.append(f"'{t}' in the output")
        if callable(want_log):
            if not want_log(log):
                problems.append(f"the router saw {log}")
        elif want_log is not None and log != want_log:
            problems.append(f"the router saw {log}, not {want_log}")
        if lapsed:
            problems.append(f"the lease ended {lapsed} times before it was renewed")
        if left:
            problems.append(f"mappings left on the router: {left}")
        # A damaged control address may lead nowhere. Then the game cannot know what the router did.
        if notes() and not name.startswith("damaged"):
            problems.append("a note of a mapping is left, though the router has none")
        for f in notes():
            os.remove(f)
        if name.startswith("damaged") and gets < 1:
            problems.append("the description was never asked for")
        if gets > max_gets:
            problems.append(f"{gets} description requests, more than {max_gets}")
        if took > 20:
            problems.append(f"took {took:.1f} s")
        if name.endswith("another external port") and f":{port + 3} ->" not in r.stderr:
            problems.append("the external port the router chose was not reported")
        print(f"{'ok  ' if not problems else 'FAIL'} {name} ({took:.1f} s)" + "".join(f"\n     {p}" for p in problems))
        if problems:
            print("     output: " + r.stderr.strip().replace("\n", "\n             "))
            failed += 1

    # More than one start. Each case is a list of what must hold.
    def killed(port, **extra):
        """A game that crashes while it has the port."""
        p = run(port, 60, **extra)
        for line in p.stderr:
            if "mapped by" in line:
                break
        p.kill()
        p.communicate()

    def next_start(port, **extra):
        p = run(port, 0, **extra)
        return p.communicate(timeout=60)[1]

    def has(port):
        with STATE.lock:
            return ("UDP", port) in STATE.mappings

    def crash(port):
        killed(port)
        yield "the crash leaves the port open", has(port) and len(notes()) == 1
        said = next_start(port + 1)
        yield "the next start closes it", not has(port) and not notes() and "an earlier session left" in said

    def refused(port):
        STATE.refuse_deletes = 2
        said = next_start(port)
        yield "the router keeps the port, and the game knows", has(port) and "did not confirm" in said and len(notes()) == 1
        next_start(port + 1)
        yield "the next start closes it", not has(port) and not notes()

    def late(port):
        next_start(port, GCN_PORTMAP_ONLY="upnp")
        yield "the game stops before the router is done", not has(port) and len(notes()) == 1
        time.sleep(2)
        yield "then the router opens the port", has(port)
        next_start(port + 1)
        yield "the next start closes it", not has(port) and not notes()

    def others(port):
        killed(port)
        with STATE.lock:
            STATE.mappings["UDP", port] = ("127.0.0.77", 0, port, "a camera")
        said = next_start(port + 1)
        yield "a port that is another device's now stays", has(port) and "an earlier session left" not in said
        yield "and the note goes", not notes()

    def elsewhere(port):
        killed(port)
        STATE.log.clear()
        next_start(port + 1, GCN_PORTMAP_GATEWAY="127.0.0.2:{pmp}", GCN_PORTMAP_ONLY="natpmp")
        yield "on another network nobody is asked", has(port) and not STATE.log and len(notes()) == 1
        next_start(port + 1)
        yield "back on the first one it is closed", not has(port) and not notes()

    def running(port):
        p = run(port, 8)
        for line in p.stderr:
            if "mapped by" in line:
                break
        next_start(port + 1)
        yield "a second game leaves the first one's port alone", has(port)
        p.communicate(timeout=60)
        yield "which closes it itself", not has(port) and not notes()

    def moved(port):
        killed(port)
        STATE.control_url = "/ctl/Moved"
        next_start(port + 1)
        yield "a router with another control address is found again", not has(port) and not notes()

    def damaged(port):
        killed(port)
        with open(notes()[0], "r+b") as f:
            text = f.read().replace(b"127.0.0.1", b"127.0.0.2")
            f.seek(0)
            f.write(text)
        with open(os.path.join(os.path.dirname(notes()[0]), "router-1-0.txt"), "wb") as f:
            f.write(os.urandom(5000))
        STATE.log.clear()
        next_start(port + 1)
        yield "a changed note sends no request off the gateway", len(notes()) == 1 and STATE.log[0] == ("upnp", "AddPortMapping")
        os.remove(notes()[0])

    again = [("UPnP, a crash", crash, {}), ("UPnP, a crash with a permanent lease", crash, dict(refuse_lease=True)),
             ("NAT-PMP, a crash", crash, dict(upnp=False)), ("a removal refused twice", refused, {}),
             ("a late answer, and the game ends", late, dict(late_adds=(1,))),
             ("the port has another owner", others, {}), ("another network", elsewhere, {}),
             ("two games", running, {}), ("the router started again", moved, {}), ("a damaged note", damaged, {})]
    for i, (name, steps, setup) in enumerate(again):
        STATE.reset(**setup)
        problems = [what for what, ok in steps(41000 + 10 * i) if not ok]
        print(f"{'ok  ' if not problems else 'FAIL'} {name}" + "".join(f"\n     not true: {p}" for p in problems))
        failed += bool(problems)
        for f in notes():
            os.remove(f)
    shutil.rmtree(folder, ignore_errors=True)
    total = len(cases) + len(again)
    print(f"{total - failed} of {total} cases passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
