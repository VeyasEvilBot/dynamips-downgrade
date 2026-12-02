# C7200 boot example

Go reference: [examples/basic](https://pkg.go.dev/github.com/tethux/dynamips-downgrade/examples/basic).

`mise run run:example` builds the native library automatically. For direct
`go run` commands, first prepare pkg-config:

```sh
mise run build:native
export PKG_CONFIG_PATH="$PWD/build/install/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
```

Set the path to a local C7200 IOS image or zip archive:

```sh
DYNAMIPS_IOS_IMAGE=/path/to/c7200-ios.zip mise run run:example
```

The program also accepts a RAM size directly:

```sh
mise exec -- go run ./examples/basic -ios /path/to/c7200-ios.zip -ram 256
```

The router boots on the native core with its console on a temporary Unix
socket, and the example attaches the terminal to it in raw mode. Press Enter
when IOS asks, answer `no` to the setup dialog, then type IOS commands.
Ctrl+] stops and releases the router. Cisco IOS images are not included here.

The enhanced line editor in the `console` package still speaks Telnet to the
legacy TCP console and does not attach to the native core yet.
