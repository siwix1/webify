package ws

import (
	"encoding/binary"
	"encoding/json"
	"log"
	"net/http"
	"sync"

	"github.com/gorilla/websocket"
	"github.com/stiantungewixoe/webify/internal/rdp"
)

var upgrader = websocket.Upgrader{
	CheckOrigin: func(r *http.Request) bool { return true },
}

// ConnectRequest is sent by the client to start an RDP session
type ConnectRequest struct {
	Hostname string `json:"hostname"`
	Port     int    `json:"port"`
	Username string `json:"username"`
	Password string `json:"password"`
	Width    int    `json:"width"`
	Height   int    `json:"height"`
	Program  string `json:"program"`
}

// InputEvent is sent by the client for keyboard/mouse input
type InputEvent struct {
	Type string `json:"type"` // "mouse", "key", or "paste"
	// Mouse fields
	X     int `json:"x"`
	Y     int `json:"y"`
	Flags int `json:"flags"`
	// Key fields
	Code int  `json:"code"`
	Down bool `json:"down"`
	// Paste fields
	Text string `json:"text"`
}

// Message types (first byte of binary WebSocket messages)
const (
	MsgTypeBitmap byte = 0x01 // Server -> Client: bitmap update
	MsgTypeReady  byte = 0x02 // Server -> Client: session ready
	MsgTypeError  byte = 0x03 // Server -> Client: error
)

// HandleWebSocket handles the WebSocket connection for an RDP session
func HandleWebSocket(w http.ResponseWriter, r *http.Request) {
	conn, err := upgrader.Upgrade(w, r, nil)
	if err != nil {
		log.Printf("WebSocket upgrade failed: %v", err)
		return
	}
	defer conn.Close()

	// Read connect request
	_, msg, err := conn.ReadMessage()
	if err != nil {
		log.Printf("Failed to read connect request: %v", err)
		return
	}

	var req ConnectRequest
	if err := json.Unmarshal(msg, &req); err != nil {
		log.Printf("Invalid connect request: %v", err)
		return
	}

	if req.Port == 0 {
		req.Port = 3389
	}
	if req.Width == 0 {
		req.Width = 1280
	}
	if req.Height == 0 {
		req.Height = 720
	}

	log.Printf("Connecting to %s:%d as %s (%dx%d)", req.Hostname, req.Port, req.Username, req.Width, req.Height)

	session := rdp.NewSession()

	var writeMu sync.Mutex

	// Start RDP connection in background
	go func() {
		if err := session.Connect(req.Hostname, req.Port, req.Username, req.Password, req.Width, req.Height, req.Program); err != nil {
			log.Printf("RDP connection error: %v", err)
			writeMu.Lock()
			sendError(conn, err.Error())
			writeMu.Unlock()
		}
	}()

	// Wait for session ready or disconnect
	select {
	case <-session.Ready:
		log.Printf("Session %d ready: %dx%d", session.ID, session.Width, session.Height)
		writeMu.Lock()
		sendReady(conn, session.Width, session.Height)
		writeMu.Unlock()
	case <-session.Done:
		log.Printf("Session %d disconnected before ready", session.ID)
		return
	}

	// Start reading input from client
	go func() {
		defer session.Disconnect()
		for {
			_, msg, err := conn.ReadMessage()
			if err != nil {
				return
			}
			var input InputEvent
			if err := json.Unmarshal(msg, &input); err != nil {
				continue
			}
			switch input.Type {
			case "mouse":
				session.SendMouse(input.Flags, input.X, input.Y)
			case "key":
				session.SendKey(input.Flags, input.Code)
			case "paste":
				for _, r := range input.Text {
					session.SendUnicode(int(r))
				}
			}
		}
	}()

	// Forward bitmap updates to client
	for {
		select {
		case update := <-session.Updates:
			writeMu.Lock()
			sendBitmapUpdate(conn, update)
			writeMu.Unlock()
		case <-session.Done:
			return
		}
	}
}

func sendBitmapUpdate(conn *websocket.Conn, update rdp.BitmapUpdate) {
	// Binary message format:
	// [1 byte type] [4 bytes x] [4 bytes y] [4 bytes w] [4 bytes h] [bitmap data...]
	header := make([]byte, 17)
	header[0] = MsgTypeBitmap
	binary.LittleEndian.PutUint32(header[1:5], uint32(update.X))
	binary.LittleEndian.PutUint32(header[5:9], uint32(update.Y))
	binary.LittleEndian.PutUint32(header[9:13], uint32(update.W))
	binary.LittleEndian.PutUint32(header[13:17], uint32(update.H))

	msg := make([]byte, len(header)+len(update.Data))
	copy(msg, header)
	copy(msg[len(header):], update.Data)

	conn.WriteMessage(websocket.BinaryMessage, msg)
}

func sendReady(conn *websocket.Conn, width, height int) {
	msg := make([]byte, 9)
	msg[0] = MsgTypeReady
	binary.LittleEndian.PutUint32(msg[1:5], uint32(width))
	binary.LittleEndian.PutUint32(msg[5:9], uint32(height))
	conn.WriteMessage(websocket.BinaryMessage, msg)
}

func sendError(conn *websocket.Conn, errMsg string) {
	msg := make([]byte, 1+len(errMsg))
	msg[0] = MsgTypeError
	copy(msg[1:], errMsg)
	conn.WriteMessage(websocket.BinaryMessage, msg)
}
