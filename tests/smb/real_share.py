#!/usr/bin/env python3
"""Runs share_ops_test against a Samba server of its own: real_share.py TEST XSMB. The server is
the user's, on this computer only (127.0.0.1), on a free port, in a folder that's thrown away;
its password is made up, and nobody's own Samba settings are read. Without Samba: skipped (77)."""
import os, pwd, signal, socket, subprocess, sys, tempfile, time

SMBD, PDBEDIT = "/usr/local/sbin/smbd", "/usr/local/bin/pdbedit"
PASSWORD = "made-up-52!"
# (Not the name of who runs this: Samba's library takes that one if it isn't told another.)
NAME = "sam@work.example"


def main():
    test, xsmb = map(os.path.abspath, sys.argv[1:3])
    if not (os.path.exists(SMBD) and os.path.exists(PDBEDIT)):
        print("Samba isn't installed")
        return 77
    if os.getuid() == 0:
        print("not as root")
        return 77
    user = pwd.getpwuid(os.getuid()).pw_name
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    with tempfile.TemporaryDirectory(prefix="fbx-smbd-") as top:
        at = lambda x: os.path.join(top, x)
        for x in ("share", "private", "state", "lock", "cache", "pid", "rpc", "log"):
            os.mkdir(at(x), 0o700)
        with open(at("names"), "w") as f:
            f.write(f"{user} = {NAME}\n")
        with open(at("smb.conf"), "w") as f:
            f.write("\n".join(["[global]", "server role = standalone server", "interfaces = 127.0.0.1/8", "bind interfaces only = yes",
                f"smb ports = {port}", "disable netbios = yes", "load printers = no", "printing = bsd", "printcap name = /dev/null",
                f"private dir = {at('private')}", f"state directory = {at('state')}", f"lock directory = {at('lock')}",
                f"cache directory = {at('cache')}", f"pid directory = {at('pid')}", f"ncalrpc dir = {at('rpc')}",
                f"log file = {at('log')}/smbd", "log level = 1", "passdb backend = tdbsam", "map to guest = never", f"username map = {at('names')}",
                "[Papers]", f"path = {at('share')}", "read only = no", f"valid users = {user}", ""]))
        subprocess.run([PDBEDIT, "-s", at("smb.conf"), "-a", "-t", "-u", user], input=f"{PASSWORD}\n{PASSWORD}\n",
                       text=True, stdout=subprocess.DEVNULL, check=True)
        with open(at("log/out"), "w") as out:
            p = subprocess.Popen([SMBD, "--foreground", "--no-process-group", "-s", at("smb.conf")],
                                 stdin=subprocess.DEVNULL, stdout=out, stderr=out, start_new_session=True)
        try:
            for _ in range(80):
                try:
                    socket.create_connection(("127.0.0.1", port), 1).close()
                    break
                except OSError:
                    if p.poll() is not None:
                        break
                    time.sleep(0.25)
            else:
                print("the server didn't answer")
            env = dict(os.environ, XSMB=xsmb, SHARE_PORT=str(port), SHARE_DISK=at("share"), SHARE_USER=NAME, SHARE_PASSWORD=PASSWORD)
            return subprocess.run([test], env=env).returncode or subprocess.run(
                [test, "--gtest_filter=Shares.ARealOneGoneIsSaid"], env=dict(env, SHARE_SERVER=str(p.pid))).returncode
        finally:
            try:
                os.killpg(p.pid, signal.SIGTERM)      # (a session of its own: only what it started)
            except ProcessLookupError:
                pass
            p.wait(10)
            # (Samba's list service has a session of its own: found by this test's settings file.)
            subprocess.run(["pkill", "-U", str(os.getuid()), "-f", "--", "--configfile=" + at("smb.conf")])


if __name__ == "__main__":
    sys.exit(main())
