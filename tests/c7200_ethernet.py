#!/usr/bin/env python3
"""Verify C7200 IOS Ethernet with two native routers and their Unix consoles.

Set DYNAMIPS_IOS_IMAGE to the local IOS image and pass the c7200-boot binary.
"""
import argparse
import os
from pathlib import Path
import re
import socket
import subprocess
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor


class Router:
    def __init__(self, number, binary, image, cards, directory):
        self.socket = socket.socket(socket.AF_UNIX)
        self.socket.settimeout(1)
        self.name = f"R{number}"
        self.interfaces = [f"FastEthernet{slot}/0" for slot, _, _ in cards]
        self.output = ""
        self.log = open(directory / f"{self.name}.log", "w")
        self.err = open(directory / f"{self.name}.err", "w")
        self.path = str(directory / f"{self.name}.sock")
        command = [
            binary, "--ios", image, "--ram", "512", "--console", self.path,
        ]
        for slot, model, link in cards:
            local, remote = link[number - 1], link[2 - number]
            command.extend(("--card", str(slot), model,
                            "--udp", str(slot), str(local), "127.0.0.1",
                            str(remote)))
        self.process = subprocess.Popen(command, stdout=self.err, stderr=self.err)

    def connect(self):
        for _ in range(500):
            try:
                self.socket.connect(self.path)
                return
            except (FileNotFoundError, ConnectionRefusedError):
                if self.process.poll() is not None:
                    raise RuntimeError(f"{self.name} exited before {self.path}")
                time.sleep(0.01)
        raise TimeoutError(self.path)

    def expect(self, pattern, seconds=100):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            found = re.search(pattern, self.output, re.M)
            if found:
                result = self.output[:found.end()]
                self.output = self.output[found.end():]
                return result
            try:
                data = self.socket.recv(65536)
            except TimeoutError:
                continue
            if not data:
                raise RuntimeError(f"{self.name} exited. See {self.err.name}")
            data = data.decode("latin-1").replace("\r", "")
            self.output += data
            self.log.write(data)
            self.log.flush()
        raise TimeoutError(f"{self.name} waiting for {pattern}: {self.output[-2048:]}")

    def send(self, line):
        self.socket.sendall((line + "\r").encode())

    def command(self, line, pattern=r"^\w+(?:\(config[^)]*\))?#\s*$"):
        self.send(line)
        return self.expect(pattern)

    def boot(self, timeout):
        started = time.monotonic()
        self.connect()
        result = self.expect(r"\[yes/no\]:|Press RETURN to get started|^Router>",
                             seconds=timeout)
        if "[yes/no]" in result:
            self.send("no")
            result = self.expect(r"Press RETURN to get started|^Router>")
        if "Press RETURN" in result:
            self.send("")
            self.expect(r"^Router>")
        self.command("show version | include uptime", r"uptime is[^\n]*\n(?:.*\n)*?Router>")
        print(f"{self.name} CLI responded in {time.monotonic() - started:.2f} s", flush=True)
        self.command("enable")
        self.command("terminal length 0")
        result = self.command("show version")
        print(result, flush=True)
        assert "491520K/32768K bytes of memory" in result
        assert f"{len(self.interfaces)} FastEthernet interface" in result

    def configure(self, address):
        assert "% Invalid" not in self.command("configure terminal")
        lines = [f"hostname {self.name}"]
        for interface in self.interfaces:
            lines.append(f"interface {interface}")
            if interface == "FastEthernet1/0":
                lines.append(f"ip address {address} 255.255.255.0")
            lines.append("no shutdown")
        lines.append("end")
        for line in lines:
            assert "% Invalid" not in self.command(line), line
        for interface in self.interfaces:
            end = time.monotonic() + 15
            while time.monotonic() < end:
                result = self.command(f"show interfaces {interface}")
                if f"{interface} is up, line protocol is up" in result:
                    print(f"{self.name} {interface} is up, line protocol is up", flush=True)
                    break
            else:
                raise RuntimeError(result)

    def close(self):
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
        self.socket.close()
        self.log.close()
        self.err.close()

def counters(text):
    return tuple(int(re.search(rf"(\d+) packets {direction}", text)[1])
                 for direction in ("input", "output"))

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--pa-only", action="store_true",
                        help="install only the slot 1 port adapter")
    parser.add_argument("--boot-timeout", type=float, default=300,
                        help="seconds to wait for IOS to reach the setup prompt")
    args = parser.parse_args()
    image = os.environ.get("DYNAMIPS_IOS_IMAGE")
    if not image:
        parser.error("set DYNAMIPS_IOS_IMAGE to a local C7200 image")
    binary = str(args.binary.resolve())
    directory = Path(tempfile.mkdtemp(prefix="c7200-ping-", dir="/tmp"))
    print("Logs in", directory, flush=True)
    slots = [(1, "PA-FE-TX")] if args.pa_only else [(0, "C7200-IO-FE"), (1, "PA-FE-TX")]
    reservation = [socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                   for _ in range(2 * len(slots))]
    try:
        for port in reservation:
            port.bind(("127.0.0.1", 0))
        ports = [port.getsockname()[1] for port in reservation]
    finally:
        for port in reservation:
            port.close()
    cards = [(slot, model, ports[2 * i:2 * i + 2])
             for i, (slot, model) in enumerate(slots)]

    routers = []
    try:
        for number in (1, 2):
            routers.append(Router(number, binary, image, cards, directory))
        with ThreadPoolExecutor(2) as pool:
            for future in [pool.submit(router.boot, args.boot_timeout) for router in routers]:
                future.result()
            for future in [pool.submit(router.configure, f"10.77.0.{i + 1}")
                           for i, router in enumerate(routers)]:
                future.result()
        r1, r2 = routers
        before = [counters(router.command("show interfaces FastEthernet1/0"))
                  for router in routers]
        # The first exchange resolves ARP. Verify all five probes on the next ping.
        print(r1.command("ping 10.77.0.2"), flush=True)
        result = r1.command("ping 10.77.0.2")
        print(result, flush=True)
        assert "Success rate is 100 percent (5/5)" in result
        for router, initial in zip(routers, before):
            result = router.command("show interfaces FastEthernet1/0")
            print(result, flush=True)
            final = counters(result)
            assert all(end > start for start, end in zip(initial, final))
            print(f"{router.name} input/output packets {initial} -> {final}")
    finally:
        for router in routers:
            router.close()
    for router in routers:
        assert router.process.returncode == 0, router.err.name
        assert not Path(router.path).exists(), router.path


if __name__ == "__main__":
    main()
