// Package dynamips embeds the native Dynamips emulator core.
//
// A Machine owns one emulated router running on a native worker thread. The
// native core never calls back into Go. Building requires the
// dynamips-native pkg-config package.
package dynamips

/*
#cgo pkg-config: dynamips-native
#include <stdlib.h>
#include <dynamips/dynamips.h>
*/
import "C"

import (
	"sync"
	"unsafe"

	"github.com/tethux/dynamips-downgrade/errs"
)

const errorSize = 1024

// Platform selects the router family.
type Platform int

const (
	C7200 Platform = iota
	C3600
	C2691
	C3725
	C3745
	C2600
	C1700
)

// Card installs a port adapter or network module in a slot.
type Card struct {
	Slot  uint32
	Model string
}

// UDPLink carries one Ethernet port over UDP, one frame per datagram.
type UDPLink struct {
	Slot, Port uint32
	LocalPort  uint16
	RemoteHost string
	RemotePort uint16
}

// Config describes one router. Zero values select platform defaults; the
// native core rejects hardware it does not model with errs.ErrUnsupported.
type Config struct {
	Platform Platform
	// Chassis, NPE or mainboard, such as "npe-400", "3640" or "2621XM".
	Chassis string
	// Midplane is the C7200 midplane, such as "vxr".
	Midplane string
	// Image is an IOS ELF image or ZIP archive. Empty runs only the ROM.
	Image string
	// ROM is a ROM microcode ELF. Empty selects the ROM built into the library.
	ROM            string
	RAMMegabytes   uint32
	ConfigRegister uint16
	// MACAddress is the chassis base MAC address; nil keeps the default.
	MACAddress []byte
	// StateDirectory is an existing directory for the native nvram and
	// bootflash files. Empty keeps them in memory.
	StateDirectory string
	// ConsoleSocket is a Unix socket path for the console. Clients may attach
	// and detach at any time; output is discarded while none is attached.
	ConsoleSocket string
	// ConsolePort is a Telnet console port, exclusive with ConsoleSocket.
	ConsolePort uint16
	// ConsoleAddress is the Telnet bind address; empty selects 127.0.0.1.
	ConsoleAddress string
	// StartupConfig and PrivateConfig are written into NVRAM at creation;
	// nil keeps the stored configuration.
	StartupConfig []byte
	PrivateConfig []byte
	Cards         []Card
	Links         []UDPLink
}

// nativeMemory owns C allocations for one call.
type nativeMemory []unsafe.Pointer

func (m *nativeMemory) string(value string) *C.char {
	if value == "" {
		return nil
	}
	text := C.CString(value)
	*m = append(*m, unsafe.Pointer(text))
	return text
}

func (m *nativeMemory) bytes(value []byte) C.dyn_bytes {
	if value == nil {
		return C.dyn_bytes{}
	}
	data := C.CBytes(append(value[:len(value):len(value)], 0))
	*m = append(*m, data)
	return C.dyn_bytes{data: (*C.char)(data), size: C.size_t(len(value))}
}

func (m *nativeMemory) array(count int, size uintptr) unsafe.Pointer {
	if count == 0 {
		return nil
	}
	data := C.calloc(C.size_t(count), C.size_t(size))
	*m = append(*m, data)
	return data
}

func (m *nativeMemory) free() {
	for _, data := range *m {
		C.free(data)
	}
}

// New creates a stopped router, loading its firmware, provisioning NVRAM and
// opening its console and links.
func New(config Config) (*Machine, error) {
	const operation = "create machine"
	if config.MACAddress != nil && len(config.MACAddress) != 6 {
		return nil, &errs.Operation{Op: operation, Kind: errs.ErrInvalidArgument,
			Cause: errs.Reason("MAC address must be 6 bytes")}
	}
	var memory nativeMemory
	defer memory.free()
	native := C.dyn_machine_config{
		platform:               C.dyn_platform(config.Platform),
		chassis:                memory.string(config.Chassis),
		midplane:               memory.string(config.Midplane),
		image:                  memory.string(config.Image),
		rom:                    memory.string(config.ROM),
		ram_megabytes:          C.uint32_t(config.RAMMegabytes),
		configuration_register: C.uint16_t(config.ConfigRegister),
		state_directory:        memory.string(config.StateDirectory),
		console_socket:         memory.string(config.ConsoleSocket),
		console_port:           C.uint16_t(config.ConsolePort),
		console_address:        memory.string(config.ConsoleAddress),
		startup_config:         memory.bytes(config.StartupConfig),
		private_config:         memory.bytes(config.PrivateConfig),
	}
	if config.MACAddress != nil {
		native.mac_address = (*C.uint8_t)(unsafe.Pointer(memory.bytes(config.MACAddress).data))
	}
	if cards := memory.array(len(config.Cards), unsafe.Sizeof(C.dyn_card{})); cards != nil {
		entries := unsafe.Slice((*C.dyn_card)(cards), len(config.Cards))
		for i, card := range config.Cards {
			entries[i] = C.dyn_card{slot: C.uint32_t(card.Slot), model: memory.string(card.Model)}
		}
		native.cards, native.card_count = (*C.dyn_card)(cards), C.size_t(len(entries))
	}
	if links := memory.array(len(config.Links), unsafe.Sizeof(C.dyn_udp_link{})); links != nil {
		entries := unsafe.Slice((*C.dyn_udp_link)(links), len(config.Links))
		for i, link := range config.Links {
			entries[i] = C.dyn_udp_link{
				slot: C.uint32_t(link.Slot), port: C.uint32_t(link.Port),
				local_port:  C.uint16_t(link.LocalPort),
				remote_host: memory.string(link.RemoteHost),
				remote_port: C.uint16_t(link.RemotePort),
			}
		}
		native.links, native.link_count = (*C.dyn_udp_link)(links), C.size_t(len(entries))
	}
	reason := (*C.char)(memory.array(errorSize, 1))
	if reason == nil {
		return nil, &errs.Operation{Op: operation, Kind: errs.ErrOutOfMemory}
	}
	var handle *C.dyn_machine
	status := C.dyn_machine_create(&native, &handle, reason, errorSize)
	if status != C.DYN_OK {
		return nil, operationError(operation, status, C.GoString(reason))
	}
	return &Machine{handle: handle}, nil
}

// State is the lifecycle state of a Machine.
type State int

const (
	// Stopped machines have not started or were stopped.
	Stopped State = iota
	// Running machines execute the guest.
	Running
	// Paused machines keep guest state without executing.
	Paused
	// Halted machines finished on their own.
	Halted
	// Failed machines stopped on a guest or console failure; see Failure.
	Failed
)

func (s State) String() string {
	switch s {
	case Stopped:
		return "stopped"
	case Running:
		return "running"
	case Paused:
		return "paused"
	case Halted:
		return "halted"
	case Failed:
		return "failed"
	}
	return "unknown"
}

// Machine is one emulated router. Its methods are safe for concurrent use.
type Machine struct {
	mu     sync.Mutex
	handle *C.dyn_machine
}

// Start cold-boots a stopped, halted or failed machine.
func (m *Machine) Start() error {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.handle == nil {
		return &errs.Operation{Op: "start", Kind: errs.ErrClosed}
	}
	reason := (*C.char)(C.calloc(errorSize, 1))
	if reason == nil {
		return &errs.Operation{Op: "start", Kind: errs.ErrOutOfMemory}
	}
	defer C.free(unsafe.Pointer(reason))
	status := C.dyn_machine_start(m.handle, reason, errorSize)
	if status != C.DYN_OK {
		return operationError("start", status, C.GoString(reason))
	}
	return nil
}

// Pause suspends a running machine.
func (m *Machine) Pause() error {
	return m.control("pause")
}

// Resume continues a paused machine.
func (m *Machine) Resume() error {
	return m.control("resume")
}

// Stop stops execution and waits for the native worker. A halted or failed
// machine keeps its state.
func (m *Machine) Stop() error {
	return m.control("stop")
}

// State reports the lifecycle state.
func (m *Machine) State() (State, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.handle == nil {
		return Stopped, &errs.Operation{Op: "state", Kind: errs.ErrClosed}
	}
	return State(C.dyn_machine_state(m.handle)), nil
}

// Failure returns the reason for the Failed state, or an empty string.
func (m *Machine) Failure() string {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.handle == nil {
		return ""
	}
	size := C.dyn_machine_failure(m.handle, nil, 0)
	if size == 0 {
		return ""
	}
	buffer := (*C.char)(C.malloc(size + 1))
	if buffer == nil {
		return errs.ErrOutOfMemory.Error()
	}
	defer C.free(unsafe.Pointer(buffer))
	C.dyn_machine_failure(m.handle, buffer, size+1)
	return C.GoString(buffer)
}

// ReadConfig returns the NVRAM startup and private configurations of a
// stopped, halted or failed machine; both are nil when NVRAM holds none.
func (m *Machine) ReadConfig() (startup, private []byte, err error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.handle == nil {
		return nil, nil, &errs.Operation{Op: "read config", Kind: errs.ErrClosed}
	}
	reason := (*C.char)(C.calloc(errorSize, 1))
	if reason == nil {
		return nil, nil, &errs.Operation{Op: "read config", Kind: errs.ErrOutOfMemory}
	}
	defer C.free(unsafe.Pointer(reason))
	var nativeStartup, nativePrivate C.dyn_bytes
	status := C.dyn_machine_read_config(m.handle, &nativeStartup, &nativePrivate, reason, errorSize)
	if status != C.DYN_OK {
		return nil, nil, operationError("read config", status, C.GoString(reason))
	}
	defer C.dyn_free(unsafe.Pointer(nativeStartup.data))
	defer C.dyn_free(unsafe.Pointer(nativePrivate.data))
	if nativeStartup.data == nil {
		return nil, nil, nil
	}
	startup = C.GoBytes(unsafe.Pointer(nativeStartup.data), C.int(nativeStartup.size))
	private = C.GoBytes(unsafe.Pointer(nativePrivate.data), C.int(nativePrivate.size))
	return startup, private, nil
}

// Close stops and releases the machine and removes its console socket.
// Closing twice is a no-op.
func (m *Machine) Close() error {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.handle != nil {
		C.dyn_machine_destroy(m.handle)
		m.handle = nil
	}
	return nil
}

func (m *Machine) control(operation string) error {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.handle == nil {
		return &errs.Operation{Op: operation, Kind: errs.ErrClosed}
	}
	var status C.dyn_status
	switch operation {
	case "pause":
		status = C.dyn_machine_pause(m.handle)
	case "resume":
		status = C.dyn_machine_resume(m.handle)
	default:
		status = C.dyn_machine_stop(m.handle)
	}
	if status != C.DYN_OK {
		return operationError(operation, status, "")
	}
	return nil
}

func operationError(operation string, status C.dyn_status, reason string) error {
	kind := errs.ErrSystem
	switch status {
	case C.DYN_ERR_INVALID_ARGUMENT:
		kind = errs.ErrInvalidArgument
	case C.DYN_ERR_INVALID_STATE:
		kind = errs.ErrInvalidState
	case C.DYN_ERR_SETUP:
		kind = errs.ErrSetup
	case C.DYN_ERR_NO_MEMORY:
		kind = errs.ErrOutOfMemory
	case C.DYN_ERR_UNSUPPORTED:
		kind = errs.ErrUnsupported
	}
	var cause error
	if reason != "" {
		cause = errs.Reason(reason)
	}
	return &errs.Operation{Op: operation, Kind: kind, Cause: cause}
}
