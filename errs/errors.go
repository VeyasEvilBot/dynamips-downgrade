package errs

import "errors"

var (
	// ErrInvalidArgument reports an invalid value at the native boundary.
	ErrInvalidArgument = errors.New("invalid argument")
	// ErrInvalidState reports an operation unavailable in the machine's current state.
	ErrInvalidState = errors.New("invalid state")
	// ErrSetup reports an image, ROM, memory layout or console endpoint that
	// could not be set up.
	ErrSetup = errors.New("setup failed")
	// ErrOutOfMemory reports a native allocation failure.
	ErrOutOfMemory = errors.New("out of memory")
	// ErrSystem reports a host failure such as thread creation.
	ErrSystem = errors.New("system error")
	// ErrIO reports a failed console read or write.
	ErrIO = errors.New("I/O error")
	// ErrClosed reports use of a closed handle.
	ErrClosed = errors.New("closed")
	// ErrUnsupported reports hardware the native core does not model.
	ErrUnsupported = errors.New("unsupported")
)

// Reason is the native explanation attached as an Operation cause.
type Reason string

func (r Reason) Error() string { return string(r) }

// Operation is a categorized failure of one embedding call. Kind is one of
// the package errors; Cause carries the native reason when there is one.
type Operation struct {
	Op    string
	Kind  error
	Cause error
}

func (e *Operation) Error() string {
	message := "dynamips: " + e.Op + ": " + e.Kind.Error()
	if e.Cause != nil {
		message += ": " + e.Cause.Error()
	}
	return message
}

// Unwrap exposes both the category and the cause to errors.Is and errors.As.
func (e *Operation) Unwrap() []error {
	if e.Cause == nil {
		return []error{e.Kind}
	}

	return []error{e.Kind, e.Cause}
}
