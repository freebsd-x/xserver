#!/usr/bin/env python3
"""xannounce's WS-Discovery over IPv6 (ff02::c), tried on lo0: Hello and Bye there, a Probe answered
with the link's IPv4 address, which gives the name; the same MessageID over IPv4 not answered
twice. Free test ports; nothing leaves this computer. wsd6.py XANNOUNCE WSD_PROBE. Without IPv6 on
lo0: skipped (77)."""
import os, pwd, re, socket, struct, subprocess, sys, time, uuid
try:
    _t = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM); _t.bind(("fe80::1", 0, 0, socket.if_nametoindex("lo0"))); _t.close()
except OSError:
    print("no IPv6 on lo0"); sys.exit(77)
x_path, helper = sys.argv[1:3]
def free(kind, fam=socket.AF_INET6, host="::1"):
    s = socket.socket(fam, kind); s.bind((host, 0)); p = s.getsockname()[1]; s.close(); return p
def free_both():
    """A UDP port free on IPv6 and IPv4 alike: xannounce takes the same number on both (CI runs
    tests side by side, so one free on IPv6 alone may be another's on IPv4)."""
    for _ in range(50):
        p = free(socket.SOCK_DGRAM)
        try:
            t = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); t.bind(("0.0.0.0", p)); t.close(); return p
        except OSError:
            pass
    sys.exit("no port free on both")
ports = {"mdns": free_both(), "wsd": free_both(), "llmnr": free_both(),
         "http": free(socket.SOCK_STREAM, socket.AF_INET, "127.0.0.1")}
lo0 = socket.if_nametoindex("lo0")
# Listening for Hello and Bye on ff02::c, before it starts. Bound to the group's address, not "::":
# a unicast Probe to ::1 on that port then can't come here instead of to xannounce (with
# SO_REUSEPORT the kernel gives a unicast datagram to one of the two).
# Made as "nobody" if this is root (CI): xannounce becomes that then, and a port is shared only
# between sockets of one user.
root = os.geteuid() == 0
if root: os.seteuid(pwd.getpwnam("nobody").pw_uid)
heard = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
if root: os.seteuid(0)
heard.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); heard.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
heard.bind(("ff02::c", ports["wsd"], 0, lo0))
heard.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_JOIN_GROUP, socket.inet_pton(socket.AF_INET6, "ff02::c") + struct.pack("@I", lo0))
heard.settimeout(0.2)
def drain(seconds):
    got, end = [], time.time() + seconds
    while time.time() < end:
        try: got.append(heard.recv(65536).decode("utf-8", "replace"))
        except socket.timeout: pass
    return got
x = subprocess.Popen([x_path, "--name", "TESTNAS", "--host", "testnas", "--port", "445", "--mdns-port", str(ports["mdns"]),
                      "--wsd-port", str(ports["wsd"]), "--http-port", str(ports["http"]), "--llmnr-port", str(ports["llmnr"]),
                      "--only-interface", "lo0"], stderr=subprocess.PIPE)
results = []
def ok(what, good, detail=""):
    results.append(good); print(("ok  " if good else "BAD ") + what + (f": {detail}" if detail else ""))
try:
    said, end = [], time.time() + 10                     # (probing, then the announcement: a
    while time.time() < end and not any("/discovery/Hello<" in m for m in said):   # busy machine's slower)
        said += drain(0.5)
    hellos = [m for m in said if "/discovery/Hello<" in m]
    ok("Hello on ff02::c", bool(hellos), f"{len(said)} heard")
    def asked(to, fam):
        """A new question, asked again (a new MessageID) if a busy machine lost the first."""
        for _ in range(3):
            got = ask(to, fam, f"urn:uuid:{uuid.uuid4()}")
            if any("ProbeMatches" in m for m in got): return got
        return got
    def ask(to, fam, mid):
        s = socket.socket(fam, socket.SOCK_DGRAM)
        if fam == socket.AF_INET6: s.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_MULTICAST_IF, lo0)
        s.settimeout(1.5)
        s.sendto(subprocess.run([helper, "probe", mid], capture_output=True, text=True).stdout.encode(), to)
        out = []
        try:
            while True: out.append(s.recv(65536).decode("utf-8", "replace"))
        except socket.timeout: pass
        s.close(); return out
    mid = f"urn:uuid:{uuid.uuid4()}"
    got = ask(("ff02::c", ports["wsd"], 0, lo0), socket.AF_INET6, mid)
    matches = [m for m in got if "ProbeMatches" in m]
    ok("a ProbeMatch over IPv6", len(matches) == 1, f"{len(got)} answers")
    xaddr = re.search(r"<wsd:XAddrs>([^<]*)</wsd:XAddrs>", matches[0]).group(1) if matches else ""
    dev = re.search(r"<wsa:EndpointReference><wsa:Address>([^<]*)</wsa:Address>", matches[0]).group(1) if matches else ""
    ok("its address is the link's IPv4 one", xaddr.startswith(f"http://127.0.0.1:{ports['http']}/"), xaddr)
    if xaddr:
        path = "/" + xaddr.split("/", 3)[3]
        c = socket.create_connection(("127.0.0.1", ports["http"]), 3)
        c.sendall(subprocess.run([helper, "get", dev, path, str(ports["http"])], capture_output=True).stdout)
        body = b""
        c.settimeout(3)
        try:
            while (b := c.recv(65536)): body += b
        except socket.timeout: pass
        c.close()
        ok("its name, from there", b" 200 " in body[:20] and b"TESTNAS" in body, body[:300])
    again = ask(("127.0.0.1", ports["wsd"]), socket.AF_INET, mid)    # (the same MessageID, over IPv4)
    ok("the same question over IPv4, not answered twice", not [m for m in again if "ProbeMatches" in m], f"{len(again)} answers")
    fresh4 = asked(("127.0.0.1", ports["wsd"]), socket.AF_INET)
    ok("a new one over IPv4, answered (so the one before was left out for being the same)", len([m for m in fresh4 if "ProbeMatches" in m]) == 1)
    fresh = asked(("::1", ports["wsd"], 0, 0), socket.AF_INET6)
    ok("a new one at ::1, answered", len([m for m in fresh if "ProbeMatches" in m]) == 1)
    heard_before = len(drain(0.3))
    x.terminate(); x.wait(5)
    byes = [m for m in drain(1.5) if "/discovery/Bye<" in m]
    ok("Bye on ff02::c", bool(byes))
finally:
    if x.poll() is None: x.terminate(); x.wait(5)
if not all(results):                                     # (what xannounce said, for the log)
    print("xannounce said:\n" + x.stderr.read().decode("utf-8", "replace")[-3000:])
sys.exit(0 if all(results) else 1)
