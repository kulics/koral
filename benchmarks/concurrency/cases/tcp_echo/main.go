package main

import (
	"fmt"
	"io"
	"net"
	"os"
	"strconv"
	"sync"
	"time"
)

// Dial with retry: a 1000-way connect burst overflows the listener backlog
// and Windows refuses connections outright. Real clients retry; both sides
// of this benchmark do.
func dial(addr string) net.Conn {
	for i := 0; ; i++ {
		c, err := net.Dial("tcp", addr)
		if err == nil {
			return c
		}
		if i >= 2000 {
			panic(err)
		}
		time.Sleep(5 * time.Millisecond)
	}
}

// Same workload as main.koral: C concurrent loopback echo connections, each
// round-tripping M fixed-size messages. argv[1]=conns, argv[2]=msgs.
func main() {
	conns, msgs, msgSize := 1000, 50, 64
	if len(os.Args) > 1 {
		conns, _ = strconv.Atoi(os.Args[1])
	}
	if len(os.Args) > 2 {
		msgs, _ = strconv.Atoi(os.Args[2])
	}

	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		panic(err)
	}
	addr := ln.Addr().String()

	var done sync.WaitGroup
	done.Add(conns * 2)

	// Connect window: a full-blast burst overflows the listener backlog and
	// gets refused (Windows especially). Both sides ramp up through the same
	// window -- the row measures echo at connection scale, not connect storms.
	window := make(chan struct{}, 64)

	start := time.Now()

	go func() {
		for i := 0; i < conns; i++ {
			conn, err := ln.Accept()
			if err != nil {
				panic(err)
			}
			go func(conn net.Conn) {
				buf := make([]byte, msgSize)
				for m := 0; m < msgs; m++ {
					if _, err := io.ReadFull(conn, buf); err != nil {
						panic(err)
					}
					if _, err := conn.Write(buf); err != nil {
						panic(err)
					}
				}
				conn.Close()
				done.Done()
			}(conn)
		}
	}()

	for c := 0; c < conns; c++ {
		go func() {
			window <- struct{}{}
			conn := dial(addr)
			<-window
			wbuf := make([]byte, msgSize)
			rbuf := make([]byte, msgSize)
			for m := 0; m < msgs; m++ {
				if _, err := conn.Write(wbuf); err != nil {
					panic(err)
				}
				if _, err := io.ReadFull(conn, rbuf); err != nil {
					panic(err)
				}
			}
			conn.Close()
			done.Done()
		}()
	}

	done.Wait()
	elapsed := time.Since(start).Nanoseconds()
	fmt.Printf("RESULT %d %d\n", conns*msgs*msgSize, elapsed)
}
