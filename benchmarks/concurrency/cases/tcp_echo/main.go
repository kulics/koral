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
			conn, err := net.Dial("tcp", addr)
			if err != nil {
				panic(err)
			}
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
