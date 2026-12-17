package console

import (
	"fmt"
	"net"
	"sync"
)

type Listener struct {
	Port int
	Host string

	ln     net.Listener
	mu     sync.Mutex
	active bool
}

type ListenerInfo struct {
	Port   int    `json:"port"`
	Host   string `json:"host"`
	Active bool   `json:"active"`
}

func (l *Listener) stop() {
	l.mu.Lock()
	if l.active {
		l.active = false
		_ = l.ln.Close()
	}
	l.mu.Unlock()
}

func (l *Listener) isActive() bool {
	l.mu.Lock()
	defer l.mu.Unlock()
	return l.active
}

func (s *Server) startListener(host string, port int) (ListenerInfo, error) {
	if host == "" {
		host = "0.0.0.0"
	}
	if port < 0 || port > 65535 {
		return ListenerInfo{}, fmt.Errorf("invalid port %d", port)
	}
	ln, err := net.Listen("tcp", net.JoinHostPort(host, fmt.Sprintf("%d", port)))
	if err != nil {
		return ListenerInfo{}, err
	}
	actualPort := ln.Addr().(*net.TCPAddr).Port
	l := &Listener{Port: actualPort, Host: host, ln: ln, active: true}

	s.mu.Lock()
	if _, exists := s.listeners[actualPort]; exists {
		s.mu.Unlock()
		_ = ln.Close()
		return ListenerInfo{}, fmt.Errorf("listener on port %d already exists", actualPort)
	}
	s.listeners[actualPort] = l
	s.mu.Unlock()

	go s.acceptLoop(l)
	return ListenerInfo{Port: actualPort, Host: host, Active: true}, nil
}

func (s *Server) acceptLoop(l *Listener) {
	for {
		conn, err := l.ln.Accept()
		if err != nil {
			l.mu.Lock()
			l.active = false
			l.mu.Unlock()
			s.mu.Lock()
			if cur, ok := s.listeners[l.Port]; ok && cur == l {
				delete(s.listeners, l.Port)
			}
			s.mu.Unlock()
			return
		}
		if tc, ok := conn.(*net.TCPConn); ok {
			_ = tc.SetKeepAlive(true)
		}
		s.addSession(conn, l.Port)
	}
}

func (s *Server) stopListener(port int) error {
	s.mu.Lock()
	l, ok := s.listeners[port]
	if ok {
		delete(s.listeners, port)
	}
	s.mu.Unlock()
	if !ok {
		return fmt.Errorf("listener on port %d not found", port)
	}
	l.stop()
	return nil
}
