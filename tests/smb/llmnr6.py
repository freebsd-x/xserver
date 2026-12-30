#!/usr/bin/env python3
"""xannounce's LLMNR over IPv6 (RFC 4795, ff02::1:3), tried on lo0 (IPv6 without a network that
has it): asked by multicast, at fe80::1 and at ::1, for our name's A and AAAA and for another
name. Ports are free test ones; nothing leaves this computer. llmnr6.py XANNOUNCE. Without IPv6
on lo0: skipped (77)."""
import os, socket, struct, subprocess, sys, time, ipaddress
try:
    socket.if_nametoindex("lo0")
    _t = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM); _t.bind(("fe80::1", 0, 0, socket.if_nametoindex("lo0"))); _t.close()
except OSError:
    print("no IPv6 on lo0"); sys.exit(77)
def free_udp6():
    s = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM); s.bind(("::1", 0)); p = s.getsockname()[1]; s.close(); return p
ports = {k: free_udp6() for k in ("mdns", "wsd", "http", "llmnr")}
x = subprocess.Popen([sys.argv[1], "--name", "TESTNAS", "--host", "testnas", "--port", "445", "--mdns-port", str(ports["mdns"]),
                      "--wsd-port", str(ports["wsd"]), "--http-port", str(ports["http"]), "--llmnr-port", str(ports["llmnr"]),
                      "--only-interface", "lo0"], stderr=subprocess.PIPE)
time.sleep(1.5)
lo0 = socket.if_nametoindex("lo0")
def ask(to, name, qtype, ident):
    q = struct.pack(">HHHHHH", ident, 0, 1, 0, 0, 0) + b"".join(bytes([len(l)]) + l.encode() for l in name.split(".")) + b"\0" + struct.pack(">HH", qtype, 1)
    s = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
    s.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_MULTICAST_IF, lo0)
    s.settimeout(1.5)
    s.sendto(q, to)
    try: r, frm = s.recvfrom(1500)
    except socket.timeout: return "no answer", None
    finally: s.close()
    rid, flags, qd, an = struct.unpack(">HHHH", r[:8])
    i = 12
    while r[i]: i += r[i] + 1
    i += 5
    got = []
    for _ in range(an):
        if r[i] & 0xC0 == 0xC0: i += 2
        else:
            while r[i]: i += r[i] + 1
            i += 1
        t, c, ttl, ln = struct.unpack(">HHIH", r[i:i + 10]); i += 10
        d = r[i:i + ln]; i += ln
        got.append(str(ipaddress.ip_address(d)) if t in (1, 28) else f"type {t}")
    return f"id {'ok' if rid == ident else 'WRONG'}, {an} answer(s) {got}", frm[0]
targets = [("ff02::1:3 on lo0", ("ff02::1:3", ports["llmnr"], 0, lo0)),
           ("fe80::1 on lo0", ("fe80::1", ports["llmnr"], 0, lo0)),
           ("::1", ("::1", ports["llmnr"], 0, 0))]
want = {("TESTNAS", 1): "['127.0.0.1']", ("testnas", 28): "['::1']"}
bad = 0
n = 1
try:
    for label, to in targets:
        for name, qt in (("TESTNAS", 1), ("testnas", 28), ("someoneelse", 1)):
            said, frm = ask(to, name, qt, 0x1200 + n); n += 1
            ok = said == "no answer" if (name, qt) not in want else said == f"id ok, 1 answer(s) {want[(name, qt)]}"
            bad += not ok
            print(f"{'ok ' if ok else 'BAD'} {label:18} {name:11} {'A' if qt == 1 else 'AAAA':4} -> {said}" + (f" (from {frm})" if frm else ""))
finally:
    x.terminate(); x.wait(5)
    err = x.stderr.read().decode().strip()
    if err: print("stderr:", err[-400:])
sys.exit(1 if bad else 0)
