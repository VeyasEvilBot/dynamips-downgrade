package dynamips_test

import (
	"bytes"
	"errors"
	"net"
	"os"
	"path/filepath"
	"strconv"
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
	_, err := dynamips.New(dynamips.Config{Image: "/nonexistent/ios.bin"})
	if !errors.Is(err, errs.ErrSetup) || !bytes.Contains([]byte(err.Error()), []byte("/nonexistent")) {
		t.Fatalf("missing image: %v", err)
	}
	_, err = dynamips.New(dynamips.Config{RAMMegabytes: 4096})
	if !errors.Is(err, errs.ErrSetup) {
		t.Fatalf("oversized RAM: %v", err)
	}
}

func TestUnsupportedHardware(t *testing.T) {
	for name, config := range map[string]dynamips.Config{
		"platform":      {Platform: dynamips.C1700},
		"C3600 chassis": {Platform: dynamips.C3600, Chassis: "3699"},
		"chassis":       {Chassis: "npe-g2"},
		"both consoles": {ConsoleSocket: filepath.Join(t.TempDir(), "c.sock"),
			ConsolePort: 1},
		"card model":   {Cards: []dynamips.Card{{Slot: 1, Model: "PA-4T+"}}},
		"card slot":    {Cards: []dynamips.Card{{Slot: 7, Model: "PA-FE-TX"}}},
		"C3600 module": {Platform: dynamips.C3600, Cards: []dynamips.Card{{Slot: 1, Model: "NM-1FE-TX"}}},
	} {
		if _, err := dynamips.New(config); !errors.Is(err, errs.ErrUnsupported) {
			t.Errorf("%s: %v", name, err)
		}
	}
	if _, err := dynamips.New(dynamips.Config{MACAddress: []byte{1}}); !errors.Is(err, errs.ErrInvalidArgument) {
		t.Errorf("short MAC address: %v", err)
	}
}

// C7200 adapters and UDP links are fitted at creation, and a restart rebinds
// the link's local port.
func TestCardsAndLinks(t *testing.T) {
	socket, err := net.ListenPacket("udp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	local := uint16(socket.LocalAddr().(*net.UDPAddr).Port) //nolint:gosec // UDP ports fit in 16 bits.
	if err := socket.Close(); err != nil {
		t.Fatal(err)
	}
	machine, err := dynamips.New(dynamips.Config{
		Cards: []dynamips.Card{{Slot: 0, Model: "C7200-IO-FE"},
			{Slot: 1, Model: "PA-FE-TX"}},
		Links: []dynamips.UDPLink{{Slot: 1, LocalPort: local,
			RemoteHost: "127.0.0.1", RemotePort: 9}},
	})
	if err != nil {
		t.Fatal(err)
	}
	defer func() {
		if err := machine.Close(); err != nil {
			t.Error(err)
		}
	}()
	for range 2 {
		if err := machine.Start(); err != nil {
			t.Fatal(err)
		}
		waitFor(t, machine, dynamips.Failed, 30*time.Second)
	}
	_, err = dynamips.New(dynamips.Config{Links: []dynamips.UDPLink{{Slot: 2,
		LocalPort: local, RemoteHost: "127.0.0.1", RemotePort: 9}}})
	if !errors.Is(err, errs.ErrSetup) {
		t.Errorf("link to an empty slot: %v", err)
	}
}

// Provisioned configurations live in the native nvram file of the state
// directory and survive a new machine.
func TestPersistence(t *testing.T) {
	directory := t.TempDir()
	machine, err := dynamips.New(dynamips.Config{
		StateDirectory: directory,
		StartupConfig:  []byte("hostname P1\nend\n"),
		PrivateConfig:  []byte{},
	})
	if err != nil {
		t.Fatal(err)
	}
	if err := machine.Close(); err != nil {
		t.Fatal(err)
	}
	machine, err = dynamips.New(dynamips.Config{StateDirectory: directory})
	if err != nil {
		t.Fatal(err)
	}
	defer func() {
		if err := machine.Close(); err != nil {
			t.Error(err)
		}
	}()
	startup, private, err := machine.ReadConfig()
	if err != nil || string(startup) != "hostname P1\nend\n" || private == nil || len(private) != 0 {
		t.Fatalf("read config: %q %q %v", startup, private, err)
	}
	for _, name := range []string{"nvram", "bootflash"} {
		if _, err := os.Stat(filepath.Join(directory, name)); err != nil {
			t.Error(err)
		}
	}
	// The C3600 keeps its configuration in its own NVRAM layout.
	c3600, err := dynamips.New(dynamips.Config{
		Platform: dynamips.C3600, Chassis: "3660", StateDirectory: t.TempDir(),
		StartupConfig: []byte("hostname C36\nend\n"),
	})
	if err != nil {
		t.Fatal(err)
	}
	defer func() {
		if err := c3600.Close(); err != nil {
			t.Error(err)
		}
	}()
	if startup, _, err := c3600.ReadConfig(); err != nil || string(startup) != "hostname C36\nend\n" {
		t.Fatalf("C3600 config: %q %v", startup, err)
	}
}

// Without IOS the ROM finds no entry point; the failure is reported, not hidden.
func TestROMOnlyLifecycle(t *testing.T) {
	machine, err := dynamips.New(dynamips.Config{})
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

// iosLimit bounds one IOS boot; DYNAMIPS_IOS_SECONDS raises it for slow
// debug builds.
func iosLimit() time.Duration {
	if seconds, err := strconv.Atoi(os.Getenv("DYNAMIPS_IOS_SECONDS")); err == nil && seconds > 0 {
		return time.Duration(seconds) * time.Second
	}
	return 5 * time.Minute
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
	machine, err := dynamips.New(dynamips.Config{Image: image, ConsoleSocket: socket})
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
		readUntil(t, conn, "Router", iosLimit())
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

func freePort(t *testing.T) uint16 {
	t.Helper()
	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer func() {
		if err := listener.Close(); err != nil {
			t.Error(err)
		}
	}()
	return uint16(listener.Addr().(*net.TCPAddr).Port)
}

func dialConsole(t *testing.T, port uint16) net.Conn {
	t.Helper()
	address := net.JoinHostPort("127.0.0.1", strconv.Itoa(int(port)))
	for range 50 {
		if conn, err := net.Dial("tcp", address); err == nil {
			return conn
		}
		time.Sleep(100 * time.Millisecond)
	}
	t.Fatalf("no Telnet console on %s", address)
	return nil
}

// promptUntil presses RETURN until want appears on the console.
func promptUntil(t *testing.T, conn net.Conn, want string, limit time.Duration) {
	t.Helper()
	deadline := time.Now().Add(limit)
	var output []byte
	buffer := make([]byte, 4096)
	for !bytes.Contains(output, []byte(want)) {
		if time.Now().After(deadline) {
			t.Fatalf("console did not show %q; tail %q", want, output[max(0, len(output)-300):])
		}
		if _, err := conn.Write([]byte("\r")); err != nil {
			t.Fatal(err)
		}
		if err := conn.SetReadDeadline(time.Now().Add(3 * time.Second)); err != nil {
			t.Fatal(err)
		}
		for {
			count, err := conn.Read(buffer)
			output = append(output, buffer[:count]...)
			if err != nil {
				break
			}
		}
	}
}

// IOS applies a provisioned startup-config, saves a change over Telnet and
// boots the saved configuration again.
func TestIOSTelnetConfig(t *testing.T) {
	image := os.Getenv("DYNAMIPS_IOS_IMAGE")
	if image == "" {
		t.Skip("set DYNAMIPS_IOS_IMAGE to boot a real C7200 image")
	}
	port := freePort(t)
	machine, err := dynamips.New(dynamips.Config{
		Image:          image,
		StateDirectory: t.TempDir(),
		ConsolePort:    port,
		StartupConfig:  []byte("hostname G7\nend\n"),
	})
	if err != nil {
		t.Fatal(err)
	}
	defer func() {
		if err := machine.Close(); err != nil {
			t.Error(err)
		}
	}()
	if err := machine.Start(); err != nil {
		t.Fatal(err)
	}
	conn := dialConsole(t, port)
	promptUntil(t, conn, "G7>", iosLimit())
	if _, err := conn.Write([]byte("enable\rconfigure terminal\rhostname G8\rend\rwrite memory\r")); err != nil {
		t.Fatal(err)
	}
	readUntil(t, conn, "[OK]", time.Minute)
	if err := conn.Close(); err != nil {
		t.Fatal(err)
	}
	if err := machine.Stop(); err != nil {
		t.Fatal(err)
	}
	startup, _, err := machine.ReadConfig()
	if err != nil || !bytes.Contains(startup, []byte("hostname G8")) {
		t.Fatalf("saved config: %q %v", startup, err)
	}
	if err := machine.Start(); err != nil {
		t.Fatal(err)
	}
	conn = dialConsole(t, port)
	defer func() {
		if err := conn.Close(); err != nil {
			t.Error(err)
		}
	}()
	promptUntil(t, conn, "G8>", iosLimit())
}
