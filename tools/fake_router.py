#!/usr/bin/env python3
"""A fake home router on 127.0.0.1, to test the runtime's port mapping (runtime/portmap.h).

    python fake_router.py <game executable>

It answers an SSDP search, serves a UPnP IGD description and its WANIPConnection control
(AddPortMapping, GetExternalIPAddress, DeletePortMapping), and answers NAT-PMP. Then it runs
`<exe> --netplay-portmap-test=<port>` in several cases, with GCN_PORTMAP_SSDP and
GCN_PORTMAP_GATEWAY pointing at itself, and checks that each mapping was made and then
removed. Everything stays on 127.0.0.1: no real router is asked anything, and no socket is
open to the network. Exit code 0 when every case passes.
"""
import http.server
import os
import socket
import struct
import subprocess
import sys
import threading

EXTERNAL_IP = "203.0.113.7"
SERVICE = "urn:schemas-upnp-org:service:WANIPConnection:1"


class State:
    def __init__(self):
        self.lock = threading.Lock()
        self.reset()

    def reset(self, refuse_lease=False, chunked=False, upnp=True, natpmp=True, natpmp_port_shift=0):
        with self.lock:
            self.mappings = {}       # (proto, port) -> (client, lease)
            self.log = []
            self.refuse_lease = refuse_lease
            self.chunked = chunked
            self.upnp = upnp
            self.natpmp = natpmp
            self.natpmp_port_shift = natpmp_port_shift


STATE = State()


def tag(xml, name):
    a = xml.find(f"<{name}>")
    b = xml.find(f"</{name}>")
    return xml[a + len(name) + 2:b] if a >= 0 and b > a else ""


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, code, body):
        data = body.encode()
        self.send_response(code)
        self.send_header("Content-Type", "text/xml")
        if STATE.chunked:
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
        if self.path != "/rootDesc.xml":
            return self.reply(404, "")
        self.reply(200, f"""<?xml version="1.0"?>
<root xmlns="urn:schemas-upnp-org:device-1-0"><device>
<deviceType>urn:schemas-upnp-org:device:InternetGatewayDevice:1</deviceType>
<deviceList><device><deviceType>urn:schemas-upnp-org:device:WANDevice:1</deviceType>
<deviceList><device><deviceType>urn:schemas-upnp-org:device:WANConnectionDevice:1</deviceType>
<serviceList><service><serviceType>{SERVICE}</serviceType><serviceId>urn:upnp-org:serviceId:WANIPConn1</serviceId>
<controlURL>/ctl/IPConn</controlURL><eventSubURL>/evt/IPConn</eventSubURL><SCPDURL>/WANIPCn.xml</SCPDURL>
</service></serviceList></device></deviceList></device></deviceList></device></root>""")

    def do_POST(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", "0"))).decode()
        action = self.headers.get("SOAPAction", "").strip('"').split("#")[-1]
        with STATE.lock:
            STATE.log.append(("upnp", action))
            if action == "AddPortMapping":
                lease = int(tag(body, "NewLeaseDuration") or "0")
                if STATE.refuse_lease and lease != 0:
                    return self.fault(725)
                key = (tag(body, "NewProtocol"), int(tag(body, "NewExternalPort")))
                STATE.mappings[key] = (tag(body, "NewInternalClient"), lease)
                return self.reply(200, self.envelope("AddPortMappingResponse", ""))
            if action == "DeletePortMapping":
                key = (tag(body, "NewProtocol"), int(tag(body, "NewExternalPort")))
                if STATE.mappings.pop(key, None) is None:
                    return self.fault(714)
                return self.reply(200, self.envelope("DeletePortMappingResponse", ""))
            if action == "GetExternalIPAddress":
                return self.reply(200, self.envelope("GetExternalIPAddressResponse",
                                                     f"<NewExternalIPAddress>{EXTERNAL_IP}</NewExternalIPAddress>"))
        self.fault(401)

    def envelope(self, name, inner):
        return (f'<?xml version="1.0"?><s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/">'
                f'<s:Body><u:{name} xmlns:u="{SERVICE}">{inner}</u:{name}></s:Body></s:Envelope>')

    def fault(self, code):
        self.reply(500, f'<?xml version="1.0"?><s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/">'
                        f'<s:Body><s:Fault><faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring>'
                        f'<detail><UPnPError xmlns="urn:schemas-upnp-org:control-1-0"><errorCode>{code}</errorCode>'
                        f'<errorDescription>x</errorDescription></UPnPError></detail></s:Fault></s:Body></s:Envelope>')


def ssdp_loop(sock, http_port):
    while True:
        data, addr = sock.recvfrom(2048)
        if not STATE.upnp or b"M-SEARCH" not in data:
            continue
        sock.sendto(("HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=120\r\n"
                     "ST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n"
                     f"LOCATION: http://127.0.0.1:{http_port}/rootDesc.xml\r\nSERVER: fake\r\n\r\n").encode(), addr)


def natpmp_loop(sock):
    while True:
        data, addr = sock.recvfrom(64)
        if not STATE.natpmp or len(data) < 2 or data[0] != 0:
            continue
        with STATE.lock:
            if data[1] == 0:
                STATE.log.append(("natpmp", "address"))
                sock.sendto(struct.pack(">BBHI", 0, 128, 0, 1) + socket.inet_aton(EXTERNAL_IP), addr)
            elif data[1] in (1, 2) and len(data) >= 12:
                _, op, _, internal, external, lifetime = struct.unpack(">BBHHHI", data[:12])
                proto = "UDP" if op == 1 else "TCP"
                if lifetime == 0:
                    STATE.log.append(("natpmp", "delete"))
                    STATE.mappings.pop((proto, internal), None)
                    mapped = 0
                else:
                    STATE.log.append(("natpmp", "map"))
                    mapped = external + STATE.natpmp_port_shift
                    STATE.mappings[(proto, internal)] = ("127.0.0.1", lifetime)
                sock.sendto(struct.pack(">BBHIHHI", 0, 128 + op, 0, 1, internal, mapped, lifetime), addr)


def main():
    exe = os.path.abspath(sys.argv[1])
    httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    http_port = httpd.server_address[1]
    ssdp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    ssdp.bind(("127.0.0.1", 0))
    threading.Thread(target=ssdp_loop, args=(ssdp, http_port), daemon=True).start()
    pmp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    pmp.bind(("127.0.0.1", 0))
    threading.Thread(target=natpmp_loop, args=(pmp,), daemon=True).start()
    ssdp_port, pmp_port = ssdp.getsockname()[1], pmp.getsockname()[1]

    cases = [
        # name, router setup, extra env, expected exit code, text expected in stderr, mapping methods seen
        ("UPnP", dict(), {}, 0, f"mapped by UPnP: external {EXTERNAL_IP}:", ["AddPortMapping", "GetExternalIPAddress", "DeletePortMapping"]),
        ("UPnP, chunked answers", dict(chunked=True), {}, 0, f"mapped by UPnP: external {EXTERNAL_IP}:",
         ["AddPortMapping", "GetExternalIPAddress", "DeletePortMapping"]),
        ("UPnP, permanent leases only", dict(refuse_lease=True), {}, 0, "mapped by UPnP",
         ["AddPortMapping", "AddPortMapping", "GetExternalIPAddress", "DeletePortMapping"]),
        ("NAT-PMP when UPnP is silent", dict(upnp=False), {}, 0, f"mapped by NAT-PMP: external {EXTERNAL_IP}:",
         ["map", "address", "delete"]),
        ("NAT-PMP, another external port", dict(upnp=False, natpmp_port_shift=3), {"GCN_PORTMAP_ONLY": "natpmp"}, 0,
         "mapped by NAT-PMP", ["map", "address", "delete"]),
        ("no router answers", dict(upnp=False, natpmp=False), {}, 2, "not mapped: UPnP: no UPnP gateway answered", []),
    ]
    failed = 0
    for i, (name, setup, extra, want_code, want_text, want_log) in enumerate(cases):
        STATE.reset(**setup)
        port = 40000 + i
        env = dict(os.environ, GCN_PORTMAP_SSDP=f"127.0.0.1:{ssdp_port}", GCN_PORTMAP_GATEWAY=f"127.0.0.1:{pmp_port}",
                   SDL_AUDIODRIVER="dummy", **extra)
        r = subprocess.run([exe, f"--netplay-portmap-test={port}"], env=env, capture_output=True, text=True, timeout=60)
        with STATE.lock:
            log = [a for _, a in STATE.log]
            left = dict(STATE.mappings)
        problems = []
        if r.returncode != want_code:
            problems.append(f"exit code {r.returncode}, not {want_code}")
        if want_text not in r.stderr:
            problems.append(f"no '{want_text}' in the output")
        if log != want_log:
            problems.append(f"the router saw {log}, not {want_log}")
        if left:
            problems.append(f"mappings left on the router: {left}")
        if name.endswith("another external port") and f":{port + 3} ->" not in r.stderr:
            problems.append("the external port the router chose was not reported")
        print(f"{'ok  ' if not problems else 'FAIL'} {name}" + "".join(f"\n     {p}" for p in problems))
        if problems:
            print("     output: " + r.stderr.strip().replace("\n", "\n             "))
            failed += 1
    print(f"{len(cases) - failed} of {len(cases)} cases passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
