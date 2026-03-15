package rdp

/*
#cgo CFLAGS: -I/opt/homebrew/include/freerdp3 -I/opt/homebrew/include/winpr3
#cgo LDFLAGS: -L/opt/homebrew/lib -lfreerdp3 -lfreerdp-client3 -lwinpr3 -lwinpr-tools3

#include <stdlib.h>

extern int rdp_connect(int sessionID, const char* hostname, int port,
                       const char* username, const char* password, int width, int height);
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
	ID       int
	Width    int
	Height   int
	Updates  chan BitmapUpdate
	Ready    chan struct{}
	Done     chan struct{}
	mu       sync.Mutex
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
func (s *Session) Connect(hostname string, port int, username, password string, width, height int) error {
	cHost := C.CString(hostname)
	defer C.free(unsafe.Pointer(cHost))
	cUser := C.CString(username)
	defer C.free(unsafe.Pointer(cUser))
	cPass := C.CString(password)
	defer C.free(unsafe.Pointer(cPass))

	result := C.rdp_connect(C.int(s.ID), cHost, C.int(port), cUser, cPass, C.int(width), C.int(height))

	removeSession(s.ID)
	close(s.Done)

	if result != 0 {
		return fmt.Errorf("rdp_connect failed with code %d", result)
	}
	return nil
}

// Go callbacks called from C

//export goOnBitmapUpdate
func goOnBitmapUpdate(sessionID C.int, x, y, w, h C.int, data unsafe.Pointer, stride, size C.int) {
	s := getSession(int(sessionID))
	if s == nil {
		return
	}

	// Copy the bitmap data so C can free it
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
