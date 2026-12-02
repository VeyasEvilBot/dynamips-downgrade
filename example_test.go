package dynamips_test

import (
	"fmt"
	"os"

	dynamips "github.com/tethux/dynamips-downgrade"
)

// Boot a C7200 whose console clients connect to a Unix socket.
func Example() {
	machine, err := dynamips.NewC7200(dynamips.C7200{
		Image:         os.Getenv("DYNAMIPS_IOS_IMAGE"),
		ConsoleSocket: "/tmp/router.sock",
		RAMMegabytes:  256,
	})
	if err != nil {
		fmt.Println(err)
		return
	}
	if err := machine.Start(); err != nil {
		fmt.Println(err)
	}
	if err := machine.Close(); err != nil {
		fmt.Println(err)
	}
}
