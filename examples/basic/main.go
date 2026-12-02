// Command basic boots a local C7200 IOS image and attaches the terminal to
// its console until Ctrl+] is pressed.
package main

import (
	"bytes"
	"errors"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"os"
	"path/filepath"
	"time"

	"golang.org/x/term"

	dynamips "github.com/tethux/dynamips-downgrade"
)

const escape = 0x1d // Ctrl+]

func main() {
	image := flag.String("ios", "", "path to a C7200 IOS image or zip archive")
	ram := flag.Uint("ram", 256, "router RAM in MiB (1-320)")
	flag.Parse()
	if *image == "" || *ram == 0 || *ram > 320 {
		flag.Usage()
		os.Exit(2)
	}
	if err := run(*image, uint32(*ram)); err != nil {
		log.Fatal(err)
	}
}

func run(image string, ram uint32) (runErr error) {
	directory, err := os.MkdirTemp("", "dynamips-example-")
	if err != nil {
		return err
	}
	defer func() { runErr = errors.Join(runErr, os.RemoveAll(directory)) }()
	socket := filepath.Join(directory, "console.sock")
	machine, err := dynamips.NewC7200(dynamips.C7200{Image: image, ConsoleSocket: socket, RAMMegabytes: ram})
	if err != nil {
		return err
	}
	defer func() { runErr = errors.Join(runErr, machine.Close()) }()
	if err := machine.Start(); err != nil {
		return err
	}
	conn, err := net.Dial("unix", socket)
	if err != nil {
		return err
	}
	defer func() { runErr = errors.Join(runErr, conn.Close()) }()
	fmt.Println("C7200 booting. Press Enter when IOS asks; Ctrl+] stops the router.")
	if term.IsTerminal(int(os.Stdin.Fd())) {
		saved, err := term.MakeRaw(int(os.Stdin.Fd()))
		if err != nil {
			return err
		}
		defer func() { runErr = errors.Join(runErr, term.Restore(int(os.Stdin.Fd()), saved)) }()
	}
	output := make(chan error, 1)
	go func() {
		_, copyErr := io.Copy(os.Stdout, conn)
		output <- copyErr
	}()
	input := make(chan error, 1)
	go func() { input <- forward(conn, os.Stdin) }()
	for {
		select {
		case err := <-input:
			return err
		case err := <-output:
			return err
		case <-time.After(time.Second):
			if state, err := machine.State(); err != nil || state == dynamips.Failed {
				return errors.Join(err, fmt.Errorf("router failed: %s", machine.Failure()))
			}
		}
	}
}

// forward copies terminal input to the console until Ctrl+] or EOF.
func forward(conn net.Conn, input io.Reader) error {
	buffer := make([]byte, 256)
	for {
		count, err := input.Read(buffer)
		chunk := buffer[:count]
		stop := false
		if index := bytes.IndexByte(chunk, escape); index >= 0 {
			chunk, stop = chunk[:index], true
		}
		if _, writeErr := conn.Write(chunk); writeErr != nil {
			return writeErr
		}
		if stop || errors.Is(err, io.EOF) {
			return nil
		}
		if err != nil {
			return err
		}
	}
}
