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

// C7200 configures a Cisco 7200 with an NPE-400. Zero values select defaults.
type C7200 struct {
	// Image is an IOS ELF image or ZIP archive. Empty runs only the ROM.
	Image string
	// ROM is a ROM microcode ELF. Empty selects the ROM built into the library.
	ROM string
	// ConsoleSocket is a Unix socket path for the console. Clients may attach
	// and detach at any time; output is discarded while none is attached.
	ConsoleSocket string
	// RAMMegabytes is 1 to 320; 0 selects 256.
	RAMMegabytes uint32
	// ConfigRegister defaults to 0x2102.
	ConfigRegister uint16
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

// NewC7200 creates a stopped C7200, loading its firmware and opening its
// console socket.
func NewC7200(config C7200) (*Machine, error) {
	image := C.CString(config.Image)
	defer C.free(unsafe.Pointer(image))
	rom := C.CString(config.ROM)
	defer C.free(unsafe.Pointer(rom))
	socket := C.CString(config.ConsoleSocket)
	defer C.free(unsafe.Pointer(socket))
	var native C.dyn_c7200_config
	if config.Image != "" {
		native.image = image
	}
	if config.ROM != "" {
		native.rom = rom
	}
	if config.ConsoleSocket != "" {
		native.console_socket = socket
	}
	native.ram_megabytes = C.uint32_t(config.RAMMegabytes)
	native.configuration_register = C.uint16_t(config.ConfigRegister)
	reason := (*C.char)(C.calloc(errorSize, 1))
	if reason == nil {
		return nil, &errs.Operation{Op: "create C7200", Kind: errs.ErrOutOfMemory}
	}
	defer C.free(unsafe.Pointer(reason))
	var handle *C.dyn_machine
	status := C.dyn_c7200_create(&native, &handle, reason, errorSize)
	if status != C.DYN_OK {
		return nil, operationError("create C7200", status, C.GoString(reason))
	}
	return &Machine{handle: handle}, nil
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
	}
	var cause error
	if reason != "" {
		cause = errs.Reason(reason)
	}
	return &errs.Operation{Op: operation, Kind: kind, Cause: cause}
}
