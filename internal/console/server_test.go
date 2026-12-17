package console

import (
	"bufio"
	"bytes"
	"encoding/json"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/gorilla/websocket"
)

func newTestServer(t *testing.T) (*Server, *httptest.Server, string) {
	t.Helper()
	dir := t.TempDir()
	payload := filepath.Join(dir, "ngwnflag")
	if err := os.WriteFile(payload, []byte("fake-payload-bytes"), 0755); err != nil {
		t.Fatal(err)
	}
	srv := NewServer(Config{LHOST: "127.0.0.1", LPORT: 4444}, payload, 18080)
	ts := httptest.NewServer(srv.Router())
	t.Cleanup(ts.Close)
	return srv, ts, payload
}

func getState(t *testing.T, base string) State {
	t.Helper()
	resp, err := http.Get(base + "/api/state")
	if err != nil {
		t.Fatal(err)
	}
	defer resp.Body.Close()
	if resp.StatusCode != 200 {
		t.Fatalf("state status %d", resp.StatusCode)
	}
	var st State
	if err := json.NewDecoder(resp.Body).Decode(&st); err != nil {
		t.Fatal(err)
	}
	return st
}

func waitForSession(t *testing.T, base string) SessionInfo {
	t.Helper()
	deadline := time.Now().Add(3 * time.Second)
	for time.Now().Before(deadline) {
		st := getState(t, base)
		if len(st.Sessions) > 0 {
			return st.Sessions[0]
		}
		time.Sleep(20 * time.Millisecond)
	}
	t.Fatal("session did not appear")
	return SessionInfo{}
}

func TestPayloadAndConfig(t *testing.T) {
	_, ts, _ := newTestServer(t)

	resp, err := http.Get(ts.URL + "/ngwnflag")
	if err != nil {
		t.Fatal(err)
	}
	body, _ := io.ReadAll(resp.Body)
	resp.Body.Close()
	if resp.StatusCode != 200 || string(body) != "fake-payload-bytes" {
		t.Fatalf("payload mismatch: %d %q", resp.StatusCode, body)
	}

	reqBody := `{"lhost":"10.0.0.9","lport":5555}`
	resp, err = http.Post(ts.URL+"/api/config", "application/json", strings.NewReader(reqBody))
	if err != nil {
		t.Fatal(err)
	}
	resp.Body.Close()
	if resp.StatusCode != 200 {
		t.Fatalf("config status %d", resp.StatusCode)
	}
	st := getState(t, ts.URL)
	if st.Config.LHOST != "10.0.0.9" || st.Config.LPORT != 5555 {
		t.Fatalf("config not updated: %+v", st.Config)
	}
	if !st.Payload.Available || st.Payload.Size == 0 {
		t.Fatalf("payload info wrong: %+v", st.Payload)
	}
}

func TestListenerSessionWebSocketAndExec(t *testing.T) {
	_, ts, _ := newTestServer(t)

	// start ephemeral listener
	resp, err := http.Post(ts.URL+"/api/listeners", "application/json",
		strings.NewReader(`{"host":"127.0.0.1","port":0}`))
	if err != nil {
		t.Fatal(err)
	}
	var li ListenerInfo
	if err := json.NewDecoder(resp.Body).Decode(&li); err != nil {
		t.Fatal(err)
	}
	resp.Body.Close()
	if resp.StatusCode != 200 || li.Port == 0 {
		t.Fatalf("listener start failed: %d %+v", resp.StatusCode, li)
	}

	conn, err := net.Dial("tcp", fmt.Sprintf("127.0.0.1:%d", li.Port))
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()

	// fake shell: echo each received line back with prefix
	go func() {
		sc := bufio.NewScanner(conn)
		for sc.Scan() {
			fmt.Fprintf(conn, "OUT:%s\n", sc.Text())
		}
	}()

	sess := waitForSession(t, ts.URL)
	if sess.Closed {
		t.Fatal("new session already closed")
	}

	wsURL := "ws" + strings.TrimPrefix(ts.URL, "http") + "/ws/sessions/" + sess.ID
	ws, _, err := websocket.DefaultDialer.Dial(wsURL, nil)
	if err != nil {
		t.Fatalf("ws dial: %v", err)
	}
	defer ws.Close()

	readUntil := func(want string) {
		t.Helper()
		deadline := time.Now().Add(2 * time.Second)
		var all bytes.Buffer
		for time.Now().Before(deadline) {
			_ = ws.SetReadDeadline(time.Now().Add(500 * time.Millisecond))
			_, data, err := ws.ReadMessage()
			if err != nil {
				continue
			}
			all.Write(data)
			if strings.Contains(all.String(), want) {
				return
			}
		}
		t.Fatalf("did not receive %q, got %q", want, all.String())
	}

	if err := ws.WriteMessage(websocket.TextMessage, []byte("hello\n")); err != nil {
		t.Fatal(err)
	}
	readUntil("OUT:hello")

	// exec API path
	resp, err = http.Post(ts.URL+"/api/sessions/"+sess.ID+"/exec",
		"application/json", strings.NewReader(`{"command":"ping"}`))
	if err != nil {
		t.Fatal(err)
	}
	resp.Body.Close()
	if resp.StatusCode != 200 {
		t.Fatalf("exec status %d", resp.StatusCode)
	}
	readUntil("OUT:ping")

	// disconnect remote side, session should become closed
	conn.Close()
	deadline := time.Now().Add(2 * time.Second)
	for {
		st := getState(t, ts.URL)
		if len(st.Sessions) == 1 && st.Sessions[0].Closed {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("session not marked closed: %+v", st.Sessions)
		}
		time.Sleep(20 * time.Millisecond)
	}

	// delete session
	req, _ := http.NewRequest(http.MethodDelete, ts.URL+"/api/sessions/"+sess.ID, nil)
	resp, err = http.DefaultClient.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	resp.Body.Close()
	st := getState(t, ts.URL)
	if len(st.Sessions) != 0 {
		t.Fatalf("session not removed: %+v", st.Sessions)
	}

	// stop listener
	req, _ = http.NewRequest(http.MethodDelete,
		fmt.Sprintf("%s/api/listeners/%d", ts.URL, li.Port), nil)
	resp, err = http.DefaultClient.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	resp.Body.Close()
	st = getState(t, ts.URL)
	if len(st.Listeners) != 0 {
		t.Fatalf("listener not removed: %+v", st.Listeners)
	}
}
