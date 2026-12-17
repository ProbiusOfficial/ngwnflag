package console

import (
	"errors"
	"net"
	"sync"
	"time"

	"github.com/gorilla/websocket"
)

const maxHistory = 512 * 1024

type wsSub struct {
	conn *websocket.Conn
	send chan []byte
	done chan struct{}
	once sync.Once
}

func (sub *wsSub) close() {
	sub.once.Do(func() {
		close(sub.done)
		_ = sub.conn.Close()
	})
}

func (sub *wsSub) writeLoop() {
	for {
		select {
		case data := <-sub.send:
			if err := sub.conn.WriteMessage(websocket.BinaryMessage, data); err != nil {
				sub.close()
				return
			}
		case <-sub.done:
			return
		}
	}
}

type Session struct {
	ID           string    `json:"id"`
	Remote       string    `json:"remote"`
	ListenerPort int       `json:"listenerPort"`
	CreatedAt    time.Time `json:"createdAt"`

	mu       sync.Mutex
	conn     net.Conn
	history  []byte
	subs     map[*wsSub]struct{}
	closed   bool
	closedAt time.Time
}

type SessionInfo struct {
	ID           string     `json:"id"`
	Remote       string     `json:"remote"`
	ListenerPort int        `json:"listenerPort"`
	CreatedAt    time.Time  `json:"createdAt"`
	Closed       bool       `json:"closed"`
	ClosedAt     *time.Time `json:"closedAt,omitempty"`
}

func newSession(id string, conn net.Conn, listenerPort int) *Session {
	return &Session{
		ID:           id,
		Remote:       conn.RemoteAddr().String(),
		ListenerPort: listenerPort,
		CreatedAt:    time.Now(),
		conn:         conn,
		subs:         make(map[*wsSub]struct{}),
	}
}

func (s *Session) Info() SessionInfo {
	s.mu.Lock()
	defer s.mu.Unlock()
	info := SessionInfo{
		ID:           s.ID,
		Remote:       s.Remote,
		ListenerPort: s.ListenerPort,
		CreatedAt:    s.CreatedAt,
		Closed:       s.closed,
	}
	if !s.closedAt.IsZero() {
		t := s.closedAt
		info.ClosedAt = &t
	}
	return info
}

func (s *Session) readLoop() {
	buf := make([]byte, 8192)
	for {
		n, err := s.conn.Read(buf)
		if n > 0 {
			s.appendOutput(buf[:n])
		}
		if err != nil {
			break
		}
	}
	s.markClosed()
}

func (s *Session) appendOutput(b []byte) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return
	}
	s.history = append(s.history, b...)
	if len(s.history) > maxHistory {
		trimmed := s.history[len(s.history)-maxHistory:]
		s.history = append([]byte(nil), trimmed...)
	}
	for sub := range s.subs {
		cp := append([]byte(nil), b...)
		select {
		case sub.send <- cp:
		default:
		}
	}
}

func (s *Session) markClosed() {
	s.mu.Lock()
	if s.closed {
		s.mu.Unlock()
		return
	}
	s.closed = true
	s.closedAt = time.Now()
	if s.conn != nil {
		_ = s.conn.Close()
	}
	s.mu.Unlock()
}

func (s *Session) destroy() {
	s.markClosed()
	s.mu.Lock()
	subs := make([]*wsSub, 0, len(s.subs))
	for sub := range s.subs {
		subs = append(subs, sub)
	}
	s.subs = make(map[*wsSub]struct{})
	s.mu.Unlock()
	for _, sub := range subs {
		sub.close()
	}
}

func (s *Session) writeInput(b []byte) error {
	s.mu.Lock()
	conn := s.conn
	closed := s.closed
	s.mu.Unlock()
	if closed || conn == nil {
		return errors.New("session closed")
	}
	_, err := conn.Write(b)
	return err
}

func (s *Session) attachWS(conn *websocket.Conn) {
	sub := &wsSub{
		conn: conn,
		send: make(chan []byte, 1024),
		done: make(chan struct{}),
	}
	s.mu.Lock()
	if len(s.history) > 0 {
		sub.send <- append([]byte(nil), s.history...)
	}
	s.subs[sub] = struct{}{}
	s.mu.Unlock()

	go sub.writeLoop()

	for {
		mt, data, err := conn.ReadMessage()
		if err != nil {
			break
		}
		if mt == websocket.TextMessage || mt == websocket.BinaryMessage {
			if err := s.writeInput(data); err != nil {
				break
			}
		}
	}

	s.mu.Lock()
	delete(s.subs, sub)
	s.mu.Unlock()
	sub.close()
}
