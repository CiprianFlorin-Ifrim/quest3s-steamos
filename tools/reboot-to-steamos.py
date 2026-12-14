#!/usr/bin/python3
"""Boot SteamOS again when SteamOS on the headset reboots (reboot/q3s-reboot-to-steamos on the headset).

SteamOS runs from RAM (fastboot boot), so a reboot lands in Android. With this running on the Mac, a reboot of SteamOS
asks the Mac first (TCP 10.42.0.2:10811, the Mac's end of the USB link). The Mac answers "ok", the headset reboots into
fastboot, and this script runs `fastboot boot <boot image>` once the headset shows up there (180 s at most). It runs
nothing else: no flash and no other fastboot command. A headset that reboots without asking (Android, a crash) is left
alone. Keep it running across headset reboots, like tools/serve-rootfs.sh.

It runs with Apple's /usr/bin/python3. With macOS's firewall on, the first run asks once whether "Python.app" may
accept incoming connections: answer Allow. Another Python (Homebrew's, for one) gets its connections dropped silently
unless it is on the firewall's allow list.

Usage: tools/reboot-to-steamos.py <boot image>
"""
import socket
import subprocess
import sys
import time

ADDR, PORT = "10.42.0.2", 10811


def log(msg):
    print(time.strftime("%F %T"), msg, flush=True)


def fastboot_device():
    try:
        out = subprocess.run(["fastboot", "devices"], capture_output=True, text=True, timeout=10).stdout
    except (OSError, subprocess.TimeoutExpired):
        return False
    return any(line.strip().endswith("fastboot") for line in out.splitlines())


def boot_when_ready(image):
    deadline = time.time() + 180
    while time.time() < deadline:
        if fastboot_device():
            log(f"headset in fastboot: fastboot boot {image}")
            r = subprocess.run(["fastboot", "boot", image], capture_output=True, text=True, timeout=120)
            log((r.stdout + r.stderr).strip().splitlines()[-1] if (r.stdout + r.stderr).strip() else f"exit {r.returncode}")
            return
        time.sleep(1)
    log("the headset did not reach fastboot within 180 s; nothing done")


def serve_once(image):
    """Accept one request on the USB link's address; return when it was handled or the link went away."""
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            s.bind((ADDR, PORT))
        except OSError:
            time.sleep(2)  # no link yet
            return
        s.listen(1)
        s.settimeout(5)
        log(f"waiting for a reboot request on {ADDR}:{PORT}")
        while True:
            try:
                conn, _ = s.accept()
            except socket.timeout:
                continue
            except OSError:
                return
            with conn:
                conn.settimeout(3)
                try:
                    line = conn.makefile().readline().strip()
                except OSError:
                    continue
                if line != "reboot-to-steamos":
                    continue
                conn.sendall(b"ok\n")
            log("SteamOS asked to come back after its reboot")
            boot_when_ready(image)
            return


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    image = sys.argv[1]
    open(image, "rb").close()
    while True:
        serve_once(image)


if __name__ == "__main__":
    main()
