package dynamips_test

import (
	"bytes"
	"errors"
	"net"
	"os"
	"path/filepath"
	"testing"
	"time"

	dynamips "github.com/tethux/dynamips-downgrade"
	"github.com/tethux/dynamips-downgrade/errs"
)

func waitFor(t *testing.T, machine *dynamips.Machine, want dynamips.State, limit time.Duration) {
	t.Helper()
	deadline := time.Now().Add(limit)
	for {
		state, err := machine.State()
		if err != nil {
			t.Fatal(err)
		}
		if state == want {
			return
		}
		if time.Now().After(deadline) {
			t.Fatalf("state %v, want %v (failure %q)", state, want, machine.Failure())
		}
		time.Sleep(10 * time.Millisecond)
	}
}

func TestSetupErrors(t *testing.T) {
	_, err := dynamips.NewC7200(dynamips.C7200{Image: "/nonexistent/ios.bin"})
	if !errors.Is(err, errs.ErrSetup) || !bytes.Contains([]byte(err.Error()), []byte("/nonexistent")) {
		t.Fatalf("missing image: %v", err)
	}
	_, err = dynamips.NewC7200(dynamips.C7200{RAMMegabytes: 4096})
	if !errors.Is(err, errs.ErrSetup) {
		t.Fatalf("oversized RAM: %v", err)
	}
}

// Without IOS the ROM finds no entry point; the failure is reported, not hidden.
func TestROMOnlyLifecycle(t *testing.T) {
	machine, err := dynamips.NewC7200(dynamips.C7200{})
	if err != nil {
		t.Fatal(err)
	}
	if err := machine.Pause(); !errors.Is(err, errs.ErrInvalidState) {
		t.Fatalf("pause while stopped: %v", err)
	}
	if err := machine.Start(); err != nil {
		t.Fatal(err)
	}
	waitFor(t, machine, dynamips.Failed, 30*time.Second)
	if machine.Failure() == "" {
		t.Fatal("failed machine has no reason")
	}
	if err := machine.Start(); err != nil {
		t.Fatalf("restart after failure: %v", err)
	}
	waitFor(t, machine, dynamips.Failed, 30*time.Second)
	if err := machine.Close(); err != nil {
		t.Fatal(err)
	}
	if err := machine.Close(); err != nil {
		t.Fatalf("second close: %v", err)
	}
	if _, err := machine.State(); !errors.Is(err, errs.ErrClosed) {
		t.Fatalf("state after close: %v", err)
	}
}

func readUntil(t *testing.T, conn net.Conn, want string, limit time.Duration) {
	t.Helper()
	deadline := time.Now().Add(limit)
	var output []byte
	buffer := make([]byte, 4096)
	for !bytes.Contains(output, []byte(want)) {
		if time.Now().After(deadline) {
			t.Fatalf("console did not show %q; tail %q", want, output[max(0, len(output)-300):])
		}
		if err := conn.SetReadDeadline(time.Now().Add(time.Second)); err != nil {
			t.Fatal(err)
		}
		count, err := conn.Read(buffer)
		var timeout net.Error
		if err != nil && (!errors.As(err, &timeout) || !timeout.Timeout()) {
			t.Fatal(err)
		}
		output = append(output, buffer[:count]...)
	}
}

// Set DYNAMIPS_IOS_IMAGE to a local C7200 image to boot real IOS.
func TestIOSConsole(t *testing.T) {
	image := os.Getenv("DYNAMIPS_IOS_IMAGE")
	if image == "" {
		t.Skip("set DYNAMIPS_IOS_IMAGE to boot a real C7200 image")
	}
	socket := filepath.Join(t.TempDir(), "console.sock")
	machine, err := dynamips.NewC7200(dynamips.C7200{Image: image, ConsoleSocket: socket})
	if err != nil {
		t.Fatal(err)
	}
	defer func() {
		if err := machine.Close(); err != nil {
			t.Error(err)
		}
		if _, err := os.Stat(socket); !errors.Is(err, os.ErrNotExist) {
			t.Errorf("console socket remains after close: %v", err)
		}
	}()
	if err := machine.Start(); err != nil {
		t.Fatal(err)
	}
	for round := range 2 {
		conn, err := net.Dial("unix", socket)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := conn.Write([]byte("\r")); err != nil {
			t.Fatal(err)
		}
		readUntil(t, conn, "Router", 3*time.Minute)
		if round == 1 {
			if _, err := conn.Write([]byte("show version\r")); err != nil {
				t.Fatal(err)
			}
			readUntil(t, conn, "Cisco IOS Software", 30*time.Second)
		}
		if err := conn.Close(); err != nil {
			t.Fatal(err)
		}
	}
	if err := machine.Pause(); err != nil {
		t.Fatal(err)
	}
	if err := machine.Resume(); err != nil {
		t.Fatal(err)
	}
	if err := machine.Stop(); err != nil {
		t.Fatal(err)
	}
	waitFor(t, machine, dynamips.Stopped, time.Second)
}
