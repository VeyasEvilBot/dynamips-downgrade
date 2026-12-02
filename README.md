# Dynamips emulator rewrite

[![Go Reference](https://pkg.go.dev/badge/github.com/tethux/dynamips-downgrade.svg)](https://pkg.go.dev/github.com/tethux/dynamips-downgrade)

This is an experimental rewrite of Dynamips into a small, composable C++23
emulator for Tethux. The aim is a slim C++ core with native modules, a shared
MIPS IR, and an AsmJit backend. A roughly 20k-line emulator is a design ambition,
not the current size or a reason to sacrifice correct device behavior.

Tethux manages workloads and virtualization orchestration. Dynamips executes
the guest and models its hardware:

| Responsibility | Owner |
| --- | --- |
| Topology, inventory, placement and provider orchestration | Tethux |
| Storage-directory leases, port allocation and external Ethernet fabric | Tethux |
| CPU execution, guest memory, address translation and interrupts | Dynamips |
| Chassis, cards, devices, console and device-attached network endpoints | Dynamips |
| Native machine lifetime and reading/writing native state files | Dynamips |

Tethux chooses storage locations and connects workloads. Native machine objects
still need explicit creation, reset, stop and teardown inside the emulator.
The rewrite does not aim to reproduce the old TCP hypervisor's orchestration.

The new core in `src/` backs the native executables and the embedding API: a
small C ABI in `include/dynamips/dynamips.h` and the root Go package. The old
VM/NIO/switch bindings are gone. The legacy C core remains only for the legacy
`dynamips` executable until its device coverage is replaced. Releases up to
v0.2.28 still publish the legacy bindings that current Tethux pins.

This is an AI-assisted learning project. AI agents helped with the binding
backfill, refactor and tests. I am using it to learn the emulator and improve my
development workflow. I do not claim this work is better than the years of
engineering behind Dynamips.

Christophe Fillot created Dynamips. Fabien Devaux, MtvE, Gordon Russell,
Jeremy Grossmann, Flávio J. Saraiva, GNS3, and other contributors maintained
and extended it. Daniel Lintott converted an earlier README to Markdown. The
repository includes [`LICENSE`](LICENSE); individual source files also carry
their own notices.

## Rewrite checkpoint

Verified on Linux amd64 on 2026-11-14 with a C7200 NPE-400 and IOS
12.4(24)T5: the guest decompresses its image, hands off to the IOS kernel,
sets up mappings and reaches an interactive privileged console:

```text
Router#show ip interface brief
Interface                  IP-Address      OK? Method Status                Protocol
Router#
```

The real-image CLI check enters enable mode, completes `show version` and
`show ip interface brief`, then stops the emulator cleanly. The embedded
runtime also boots IOS from a provisioned startup-config over its Telnet
console, saves a changed configuration with `write memory` to the native NVRAM
file and boots it again. IOS 15.2S and 15.3XB C7200 images execute the trap,
overflow-checked arithmetic, 64-bit variable shift and FPU move instructions
they need.

The two-router check uses IOS 12.4(24)T5, 512 MiB per NPE-400, a
C7200-IO-FE in slot 0 and a PA-FE-TX in slot 1. Both guests report
`491520K/32768K bytes of memory` and bring up both FastEthernet interfaces.
With `10.77.0.1/24` and `10.77.0.2/24` on the slot 1 interfaces, IOS
reports five of five replies after ARP resolution and both sets of interface
counters advance. The slot 1 link also passes with slot 0 empty. The check
stops both emulators and verifies console socket cleanup. Erased, unformatted
bootflash still produces a filesystem warning at startup. Linked cold starts
still have a boot-time gap. The IOS image used
a longer configuration path when its Ethernet line protocols came up.
Cisco images are distributed separately.

The standalone boot runner also supports C3600 chassis selection for the
3620, 3640 and 3660. These models expose the chassis EEPROM and FPGA,
GT64010 or GT64120 PCI configuration, and an NS16552 console and AUX port.
The 3620 IOS 12.2(26c), 3640 IOS 12.4(25d) and 3660 IOS 12.4(15)T14
images each reach the console and answer `show version`. The C3600 uses
in-memory bootflash and NVRAM. Network modules, NIO endpoints and C3600
support in the C and Go embedding APIs remain future work.

On Linux amd64, a paired release boot check pinned both cores to one host
CPU. Time to a CLI that answered `show version | include uptime` was 3.8 s
vs. 6.8 s on the 3620, 4.5 s vs. 8.5 s on the 3640, and 8.5 s vs. 10.0 s on
the 3660 (new core vs. legacy).

| Area | Implemented in the new core | Remaining limits |
| --- | --- | --- |
| CPU/JIT | MIPS64 integer operations including traps and overflow-checked ADD/SUB, branches and delay slots, HI/LO, CP0, LL/SC, COP1 bit, register and memory transfers | No full floating-point implementation |
| IR | Compact 16-byte nodes, bounded storage, readable printing and optimization passes | More lowering and optimization work remains |
| Memory | CPU-owned segments/privilege and TLB translation, physical regions, big-endian RAM/MMIO, coherent PCI bus-master RAM writes | Wider CPU models and additional DMA devices remain |
| Code dispatch | Native AMD64 blocks, writable guest code, byte-change checks and CACHE maintenance | More profiling and architectural validation needed |
| Machine | ELF/ZIP loading, built-in ROM, NPE-400 geometry with 1–512 MiB RAM, bounded ROMMON variable updates, direct terminal, optional Unix or Telnet console, an embedded worker-thread lifecycle with reattachable console, and NVRAM/bootflash state files with IOS NVRAM-filesystem startup and private configurations | The standalone CLI accepts one console client per run; compressed NVRAM configurations are reported as unsupported |
| Devices | SCN2681 console/aux with IRQs, EEPROM, FPGA, DS1620/voltage inputs, Intel bootflash, GT64120 PCI routing and linked RAM DMA, two empty CL-PD6729 sockets, and DEC21140 FastEthernet on C7200-IO-FE and PA-FE-TX | CL-PD6729 card memory, additional GT64120 DMA modes and other port adapters remain |
| Time | CP0 Count/Compare, wired-OR device IRQ routing and eligible interrupt delivery at block boundaries | Virtual instruction-based timing; deterministic event scheduling remains |

Translation-cache invalidation revalidates executable backing independently of
compiled-code reuse; byte comparisons still detect writes through aliases.
Native outcomes distinguish delivered overflow/syscall/breakpoint, TLB refill/invalid/modified
and address exceptions from host failures and charge only the executed prefix
and faulting instruction slot. Annulled
branch-likely delay slots do not advance virtual time. Memory dispatch
can compile shorter straight-line prefixes for small budgets; a branch and
its delay slot still require a budget of at least two. Interpreter and native
execution share exception entry, including EPC/BD, BadVAddr, Context/XContext,
EntryHi and refill vectors. Physical bus and unsupported-device failures remain
explicit emulator errors. Privileged-instruction legality is not complete.
The standalone machine wires the UART to hardware interrupt input 5.
Deterministic device events remain migration work. Disabled RM7000 PerfControl
state is modeled; enabling performance counting returns an explicit unsupported
failure. A bounded
independent integer interpreter executes cold blocks and provides differential
checks.

The execution cache retains 65,536 entries in four-way sets by default. Cold
integer blocks use an independent interpreter before native promotion; entries
that stay hot for 8,191 native calls are promoted to observed paths, with local
loop traces as the fallback. Inline native loads and stores probe a 4,096-entry
first-level translation cache and bump RAM write versions directly; watched
code, reservations and non-RAM backing take the checked helpers. RAM write versions, opaque-callback epochs and byte checks preserve
code coherency, including physical aliases. Checked native RAM probes retain
fault/MMIO fallbacks. Traces stop for instruction budgets, timer deadlines,
code changes and device-service boundaries. Native calls reuse a per-slice
execution session; fault and exception metadata is decoded on those exits.

The standalone machine owns its RAM and routes runtime writes through the memory
APIs, allowing reuse of validated page versions across execution slices. Borrowed
backing is checked between slices, and opaque callbacks require a fresh proof.
The CPU MMU translation callback explicitly preserves guest state. Exact decoded
Count-wait loops can execute in batches bounded by the existing instruction,
block and Compare limits; other instruction streams retain the ordinary tiers.
Speculative discovery requires a guest-state-preserving translation contract.
Hot ordered paths can include nested calls and guarded returns, with exact source
validation across physical aliases and repeated guest PCs. Paths are bounded by
32 blocks, 256 words and four translated pages; direct exits back to a path's
root continue natively. A native call runs to the caller's instruction, block
and Compare limits; regions cannot change interrupt state without exiting.
Exceptions, ERET and CP0 writes flush translation caches only when privilege,
ERL, KX/SX/UX or the ASID change. Dispatcher-owned code descriptors use an
explicit stable-range contract; general callers retain live descriptor checks.
The standalone frontend services host I/O every 16,384 guest blocks.
Interrupts are still taken between native calls, Count timing is unchanged and
idle console polling stays capped at 1 kHz; longer slices let exact Count-wait
batches and dispatch amortize per-slice host work.

A CPU-pinned screen using the same IOS 12.4(24)T5 image measured median launch to
`Router>` of 13.77 s for the rewrite and 14.10 s for legacy (four interleaved
pairs; every rewrite start finished first, about 2% less time). Banner to prompt
was equal at about 13.05 s, so the lead comes from early boot. The previous
checkpoint measured 22.02 s. These are host-specific startup checkpoints; they
do not establish sustained throughput or networking performance. See
`benchmarks/README.md` for reproduction commands.

Unsupported operations report typed failures. Reaching the banner does not
prove that other images, networking, persistence or teardown are ready.

## Build and run

Use xmake, Clang with C++23 module support, and a C++23 standard library.
Install libelf, libpcap and libnsl development files; the legacy core links
libnsl. The xmake configuration resolves
the other declared dependencies, including AsmJit, Asio, zlib and minizip.
The new native backend currently targets Linux amd64.

```nu
mise run run:ios -- /path/to/c7200-ios.zip
```

This task builds an isolated release profile in `tools/boot-release`, leaving
the development configuration available for clangd. ELF images are also
accepted. The C7200 ROM is built into the executable; `--rom` overrides it. `--stop-at-handoff` stops before kernel execution; `--budget N` limits
execution for diagnosis. Without a budget it runs until a stop or failure.
Use `run:ios:dev` to run the current development configuration instead.
`c7200-boot` and `run:c7200` remain diagnostic compatibility entry points.
Select a C3600 chassis in the standalone boot runner with `--platform c3600`
and `--chassis 3620`, `--chassis 3640`, or `--chassis 3660`. For example:

```sh
mise run run:c7200 -- --platform c3600 --chassis 3640 --stdio --ios /path/to/c3640-ios.bin
```

`c7200-boot` and `run:c7200` also accept `--ram MB`, `--card SLOT MODEL`
and `--udp SLOT LOCAL_PORT REMOTE_HOST REMOTE_PORT`. Configure a C7200-IO-FE
in slot 0 or a PA-FE-TX in slots 1–6. Each card exposes port 0. For a
two-router IOS check, build `c7200-boot`, set `DYNAMIPS_IOS_IMAGE` to a
local 12.4(24)T5 image and run `python3 tests/c7200_ethernet.py /path/to/c7200-boot`.
Pass `--pa-only` to run the check with just the UDP link on slot 1.

`jit-playground` is a development fixture. The legacy `dynamips` executable
retains its existing behavior.

The production CLI uses CLI11 and a thin command frontend over the native
runner. It opens the current terminal directly, without a socket or helper
process. Ctrl-C goes to IOS and Ctrl-] exits while restoring the terminal.
The embedding API shares the same router composition but not CLI parsing; no
IPC service is involved.

For an optional Unix console, start the emulator in one terminal, then
connect from another. Execution waits for the first console connection:

```sh
mise run run:ios -- /path/to/c7200-ios.zip --console /tmp/c7200.sock
```

```sh
python3 tools/console.py /tmp/c7200.sock
```

Startup can be quiet for several minutes after the banner; a connected terminal
does not echo input until the guest enables it. Press Enter when IOS requests
it. The client forwards Ctrl-C to IOS; Ctrl-]
disconnects the terminal client. Stop the emulator with Ctrl-C in its own
terminal. This standalone console accepts one connection per run. `--dump-state`
prints CPU diagnostics on guest exceptions and execution stops.

For development, prepare module consumers and the compilation database, then
run the focused checks for the behavior being changed:

```nu
mise run compiledb
mise run test:core
mise run test:console
mise run test:cli
mise run test:machine
mise run test:boot
mise run lint:cpp:jit ::: lint:clangd
```

`test:boot` rebuilds the CPU and machine consumers together before testing.
`test:core` covers JIT, memory and device suites; `test:console` uses real Unix
streams. Run the real IOS command after boot-path changes and record the next
concrete blocker. A boot does not replace packet, persistence or teardown tests.

The standalone real-image CLI check uses the supplied native executable and
image, answers the initial setup prompts, and requires completed `show version`
and `show ip interface brief` commands at `Router#`:

```sh
python3 tests/ios_cli.py --binary /path/to/c7200-boot --ios /path/to/c7200-ios.zip
```

Its console transcript and diagnostics are written to `build/ios-cli/`.

`mise run test` builds the legacy libraries and executable, runs registered
native tests and runs Go tests against freshly installed native archives.
`mise run check` combines repository policy, lint and test tasks. Use focused
tasks during iteration; benchmarks remain separate. `mise run compiledb`
prepares the module compilation database used by clangd and Clang analysis.

## Core layout and execution contracts

`src/jit/` owns decoding, IR, optimization, native emission, dispatch and guest
memory. `src/machine/` composes the chassis, image loading and boot state.
`src/devices/` models hardware; `src/host/` supplies owned host resources and
Asio console transport. `modules/asmjit.cppm` wraps the emitter dependency.

CPU and device execution have one owner. Guest loads and stores use cached
translation and typed cold-path failures. Mapping owners can batch invalidations
before resuming execution. The architectural TLB is distinct from the host
translation caches. The CPU MMU applies RM7000-family segment and privilege
rules before resolving RAM, ROM or MMIO through physical regions. Checked native
RAM probes retain helper fallbacks. Host writers must use `write_physical()` for
canonical RAM so code-page versions, active code monitoring and LL/SC reservations
stay coherent; raw host writes during execution bypass that contract.

The DS1620 model uses a fixed 22°C ambient, edge-driven serial communication,
nine-bit thresholds, sticky alarms and retained nonvolatile settings. START
performs one synchronous conversion; conversion/EEPROM-write latency and
continuous conversion scheduling remain unmodeled.

The NPE-400 accepts up to 512 MiB of RAM. The first 256 MiB starts at
physical address zero, and supplemental I/O memory starts at `0x20000000`.

The NPE-400 environment ADC exposes configurable raw voltage inputs with a
nominal midpoint default. PSU enable bits gate their corresponding inputs;
conversion latency is not modeled. The CL-PD6729 exposes two empty PCMCIA
sockets through GT64120 PCI configuration and I/O space. Bootflash models four
interleaved Intel 28F016SA chips with identification, status, programming and
block erase. Its erased backing, NVRAM and updated ROMMON variables are volatile
across process restarts; ROMMON updates survive machine reset. These devices
do not provide a saved-state or persistent-storage contract yet.

The DEC21140 uses big-endian descriptors and a PCI memory BAR. Its PHY reports
link when an endpoint is attached. DMA completions raise port interrupts
through the midplane FPGA. The UDP endpoint carries one Ethernet frame per
datagram. Each service slice retains guest descriptors during transmit
backpressure and a pending received datagram while the guest ring is full.
UDP delivery remains best effort once traffic reaches the host socket.

Devices use bounded FIFOs and run service hooks between bounded execution
slices. MMIO callbacks do not perform host I/O. Asio transport stages bytes and
retains unwritten data through partial writes and backpressure. Shutdown must
settle callbacks before releasing their buffers. Device and memory mappings
borrow their backing objects, which must outlive execution.

The immutable playground dispatcher requires sealed executable backing and
rejects writable aliases. The chassis uses writable-code dispatch with bounded
byte comparisons and mapping invalidation. Direct host writes must obey the
selected dispatch and LL/SC reservation contracts; borrowed memory is not a
concurrently writable interface.

## JIT and device playground

The small harness exercises native MIPS translation, RAM and queued MMIO UART
without a Cisco image. Inspect its IR and registers, supply instruction words,
or run an RX-to-TX echo guest:

```nu
mise run run:jit -- --dump-ir --registers
mise run run:jit -- --echo "hello devices"
```

The default example is in `src/jit/example.cppm`. The harness maps code at
`0x1000`, RAM at `0x2000`, and console TX/status/RX word registers at
`0x8000`, `0x8004` and `0x8008`. TX and RX each have a bounded 1024-byte FIFO.
The shared FIFO has one owner, without concurrent producer/consumer support.

For a live Unix console, run the first command in one terminal and the second
in another:

```nu
mise run run:jit -- --console /tmp/dynamips-console.sock
socat STDIO UNIX-CONNECT:/tmp/dynamips-console.sock
```

The echo session finishes after the client half-closes input and queued output
is drained. Ctrl-C or SIGTERM cancels pending I/O. The listener refuses existing
paths and removes its own socket on shutdown. This playground session does not
support reconnecting clients.

## Embedding API

The C ABI and the Go package expose the same small surface. A machine handle
owns one emulated router on a native worker thread; the core never calls back
into the embedder. Create a router from one configuration value, then start,
pause, resume, stop, read its state, failure reason and saved configuration,
and close it:

```go
machine, err := dynamips.New(dynamips.Config{
	Platform:       dynamips.C7200,
	Image:          "/path/to/c7200-ios.zip",
	StateDirectory: "/var/lib/router1",
	ConsolePort:    2001,
	StartupConfig:  []byte("hostname R1\nend\n"),
})
if err != nil {
	return err
}
defer machine.Close()
if err := machine.Start(); err != nil {
	return err
}
```

Zero values select defaults: the built-in ROM, 256 MiB RAM and configuration
register 0x2102. The console is either a raw byte stream on a Unix socket or a
Telnet server on a TCP port; clients may attach and detach at any time and
output is discarded while none is attached. A state directory holds the native
`nvram` (IOS NVRAM filesystem) and `bootflash` files, so `write memory` survives
restarts and new machines; without one they live in memory. A startup or
private configuration given at creation replaces the stored one, and
`ReadConfig` returns both from a stopped machine. `Start` cold-boots a
stopped, halted or failed machine. Guest and console failures move the machine
to `Failed` with a reason instead of being hidden. Errors are `errs.Operation`
values categorized by `errs.ErrSetup`, `ErrInvalidState`, `ErrInvalidArgument`,
`ErrUnsupported`, `ErrOutOfMemory`, `ErrSystem` and `ErrClosed`. C callers use
`dyn_machine_create`, `dyn_machine_*`, `dyn_machine_read_config`, `dyn_free`
and `dyn_machine_destroy`; see the header for the contract.

The configuration already names every platform, chassis, card and UDP link
the Tethux provider needs. The API grows only with implemented hardware:
creating a machine with a platform, chassis, card, link or MAC address the
core does not model yet fails with `ErrUnsupported` rather than being ignored.
Today that accepts the C7200 NPE-400 on a VXR midplane, with a C7200-IO-FE
in slot 0, PA-FE-TX adapters in slots 1–6 and a UDP link on port 0 of each,
and the C3620, C3640 and C3660 (`chassis` "3620", "3640" or "3660"; 3640 by
default) without network modules, each with NVRAM persistence and either
console. A link to an empty slot is a setup error; a restart releases the
link's local port before binding it again.

`mise run build:native` installs `libdynamips-native.a`, its static AsmJit,
minizip and zlib archives, the header and `pkgconfig/dynamips-native.pc` into
`build/install`. Go and C consumers link through that pkg-config package;
libelf and the C++ runtime stay system libraries:

```sh
mise run build:native
export PKG_CONFIG_PATH="$PWD/build/install/lib/pkgconfig"
go test -a -count=1 ./...
```

`mise run test:native` runs the C consumer test and the native lifecycle test.
`DYNAMIPS_IOS_IMAGE=/path/to/c7200-ios.zip mise run test:ios` also boots real
IOS through both the native runtime and the Go package: it reattaches console
clients, runs `show version`, pauses, resumes, stops and restarts, and checks
socket cleanup. Use `go build -a` or `go test -a -count=1` after replacing the
native archives; Go may otherwise reuse cached cgo output.

`mise run package:native` stages the same files in `build/release` for
GoReleaser; pushing a `v*` tag publishes them. The
[standalone consumer example](examples/consumer/) still pins the published
v0.2.28 legacy bindings. The [C7200 example](examples/basic/README.md) boots
an image and attaches the terminal to its console:

```nu
with-env {DYNAMIPS_IOS_IMAGE: /path/to/c7200-ios.zip} { mise run run:example }
```

## Next rewrite steps

1. Identify the hardware behind the unmapped guest access at `0x10000403`
   and implement the corresponding bounded device behavior; PCMCIA identity
   remains incomplete.
2. Extend missing CPU instructions, guest exceptions and device interrupts with
   focused semantic tests and real-image checks.
3. Extend the MMIO and service models to additional cards and verify their
   packet delivery, shutdown and native state files.
4. Grow the embedding API with port adapters, NIOs, persistence and a TCP
   console as they are implemented, then move Tethux to it. Keep topology and
   provider orchestration in Tethux.
5. Retire legacy implementations only after their required consumers use the
   replacement. Reuse useful C++ helpers; do not port utilities just to reduce
   the number of C files.

## Architecture checks

`mise run lint:architecture` checks `.repolint-architecture.toml` using the sibling
`../repolint` checkout. Set `REPOLINT_SOURCE` for another checkout or `REPOLINT_BIN`
for a built checker containing the new rules. `mise run check` combines these
contracts with the Go policy, lint and embedding test tasks. Required
rules cannot be disabled through the configuration.

The published Go tool still reads `.repolint.toml`. The architecture checker
needs a repolint release before its rules can join the published-tool CI gate.

## Native CI coverage

The Native rewrite workflow runs debug and release test jobs, ASan/UBSan, and
module-aware clangd checks. It builds the new CPU/interpreter, MMU/exceptions,
physical memory, devices, host helpers, machine, CLI and terminal consumers.
The Go policies workflow lints and tests the Go embedding API against the
native library.
Failures retain native logs and test diagnostics; superseded runs are cancelled.

The same runner can be used locally, sequentially:

```sh
bash tools/ci/native-core.sh check debug
bash tools/ci/native-core.sh check release
bash tools/ci/native-core.sh sanitize
bash tools/ci/native-core.sh clangd
```

CI uses the existing Clang 19/GCC 14 toolchain. Local validation of this change
used Clang 21; the CI jobs establish Clang 19 compatibility. CI does not download
Cisco images: it tests the bundled ROM boundary and generated instruction-level
fixtures. Real IOS prompt/command checks remain a separate local-image test.

Strict `bash tools/ci/native-core.sh tidy` retains warnings as errors. The existing
Asio allocator diagnostic through unchanged `tests/console.cpp` still needs a
fix before that full task can become a required CI gate; it is not suppressed.
The changed frontend/transport sources pass the focused checks.
