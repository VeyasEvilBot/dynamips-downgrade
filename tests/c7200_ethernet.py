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
    def __init__(self, number, binary, image, ports, directory):
        self.socket = socket.socket(socket.AF_UNIX)
        self.socket.settimeout(1)
        self.name = f"R{number}"
        self.output = ""
        self.log = open(directory / f"{self.name}.log", "w")
        self.err = open(directory / f"{self.name}.err", "w")
        self.path = str(directory / f"{self.name}.sock")
        command = [
            binary, "--ios", image, "--ram", "512", "--console", self.path,
            "--card", "0", "C7200-IO-FE", "--card", "1", "PA-FE-TX",
        ]
        for slot, link in enumerate((ports[:2], ports[2:])):
            local, remote = link[number - 1], link[2 - number]
            command.extend(("--udp", str(slot), str(local), "127.0.0.1",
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

    def boot(self):
        started = time.monotonic()
        self.connect()
        result = self.expect(r"\[yes/no\]:|Press RETURN to get started|^Router>",
                             seconds=300)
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
        assert "2 FastEthernet interfaces" in result

    def configure(self, address):
        assert "% Invalid" not in self.command("configure terminal")
        for line in (f"hostname {self.name}", "interface FastEthernet0/0", "no shutdown",
                     "interface FastEthernet1/0", f"ip address {address} 255.255.255.0",
                     "no shutdown", "end"):
            assert "% Invalid" not in self.command(line), line
        for interface in ("FastEthernet0/0", "FastEthernet1/0"):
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
    args = parser.parse_args()
    image = os.environ.get("DYNAMIPS_IOS_IMAGE")
    if not image:
        parser.error("set DYNAMIPS_IOS_IMAGE to a local C7200 image")
    binary = str(args.binary.resolve())
    directory = Path(tempfile.mkdtemp(prefix="c7200-ping-", dir="/tmp"))
    print("Logs in", directory, flush=True)
    reservation = [socket.socket(socket.AF_INET, socket.SOCK_DGRAM) for _ in range(4)]
    try:
        for port in reservation:
            port.bind(("127.0.0.1", 0))
        ports = [port.getsockname()[1] for port in reservation]
    finally:
        for port in reservation:
            port.close()

    routers = []
    try:
        for number in (1, 2):
            routers.append(Router(number, binary, image, ports, directory))
        with ThreadPoolExecutor(2) as pool:
            for future in [pool.submit(router.boot) for router in routers]:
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
