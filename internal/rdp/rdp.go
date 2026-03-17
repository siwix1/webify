package rdp

/*
#cgo CFLAGS: -I/opt/homebrew/include/freerdp3 -I/opt/homebrew/include/winpr3
#cgo LDFLAGS: -L/opt/homebrew/lib -lfreerdp3 -lfreerdp-client3 -lwinpr3 -lwinpr-tools3

#include <stdlib.h>

extern int rdp_connect(int sessionID, const char* hostname, int port,
                       const char* username, const char* password, int width, int height,
                       const char* program);
extern void rdp_send_mouse(int sessionID, int flags, int x, int y);
extern void rdp_send_key(int sessionID, int flags, int code);
extern void rdp_send_unicode(int sessionID, int code);
extern void rdp_disconnect_session(int sessionID);
*/
import "C"

import (
	"fmt"
	"sync"
	"unsafe"
)

// BitmapUpdate represents a dirty region of the screen
type BitmapUpdate struct {
	X, Y, W, H int
	Data        []byte
}

// Session represents an active RDP connection
type Session struct {
	ID      int
	Width   int
	Height  int
	Updates chan BitmapUpdate
	Ready   chan struct{}
	Done    chan struct{}
}

var (
	sessions   = make(map[int]*Session)
	sessionsMu sync.RWMutex
	nextID     int
)

// NewSession creates a new RDP session
func NewSession() *Session {
	sessionsMu.Lock()
	defer sessionsMu.Unlock()

	nextID++
	s := &Session{
		ID:      nextID,
		Updates: make(chan BitmapUpdate, 100),
		Ready:   make(chan struct{}),
		Done:    make(chan struct{}),
	}
	sessions[s.ID] = s
	return s
}

func getSession(id int) *Session {
	sessionsMu.RLock()
	defer sessionsMu.RUnlock()
	return sessions[id]
}

func removeSession(id int) {
	sessionsMu.Lock()
	defer sessionsMu.Unlock()
	delete(sessions, id)
}

// Connect starts the RDP connection (blocks until disconnected)
// If program is non-empty, launches in RemoteApp mode showing only that application.
func (s *Session) Connect(hostname string, port int, username, password string, width, height int, program string) error {
	cHost := C.CString(hostname)
	defer C.free(unsafe.Pointer(cHost))
	cUser := C.CString(username)
	defer C.free(unsafe.Pointer(cUser))
	cPass := C.CString(password)
	defer C.free(unsafe.Pointer(cPass))
	cProg := C.CString(program)
	defer C.free(unsafe.Pointer(cProg))

	result := C.rdp_connect(C.int(s.ID), cHost, C.int(port), cUser, cPass, C.int(width), C.int(height), cProg)

	removeSession(s.ID)
	close(s.Done)

	if result != 0 {
		return fmt.Errorf("rdp_connect failed with code %d", result)
	}
	return nil
}

// SendMouse sends a mouse event to the RDP session
func (s *Session) SendMouse(flags, x, y int) {
	C.rdp_send_mouse(C.int(s.ID), C.int(flags), C.int(x), C.int(y))
}

// SendKey sends a keyboard event to the RDP session
func (s *Session) SendKey(flags, code int) {
	C.rdp_send_key(C.int(s.ID), C.int(flags), C.int(code))
}

// SendUnicode sends a unicode character (key down + up) to the RDP session
func (s *Session) SendUnicode(code int) {
	C.rdp_send_unicode(C.int(s.ID), C.int(code))
}

// Disconnect terminates the RDP session
func (s *Session) Disconnect() {
	C.rdp_disconnect_session(C.int(s.ID))
}

// Go callbacks called from C

//export goOnBitmapUpdate
func goOnBitmapUpdate(sessionID C.int, x, y, w, h C.int, data unsafe.Pointer, stride, size C.int) {
	s := getSession(int(sessionID))
	if s == nil {
		return
	}

	buf := make([]byte, int(size))
	copy(buf, unsafe.Slice((*byte)(data), int(size)))

	select {
	case s.Updates <- BitmapUpdate{
		X: int(x), Y: int(y), W: int(w), H: int(h),
		Data: buf,
	}:
	default:
		// Drop frame if channel is full
	}
}

//export goOnReady
func goOnReady(sessionID C.int, width, height C.int) {
	s := getSession(int(sessionID))
	if s == nil {
		return
	}
	s.Width = int(width)
	s.Height = int(height)
	close(s.Ready)
}

//export goOnDisconnect
func goOnDisconnect(sessionID C.int) {
	// Session cleanup handled in Connect()
}
