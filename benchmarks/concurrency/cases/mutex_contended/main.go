package main

import (
	"fmt"
	"sync"
	"time"
)

// Same workload as main.koral: 8 goroutines x 200k lock/increment/unlock on
// one counter behind a sync.Mutex.
func main() {
	const threadsN = 8
	const perThread = 200_000
	var mu sync.Mutex
	count := 0
	var wg sync.WaitGroup
	wg.Add(threadsN)
	start := time.Now()
	for t := 0; t < threadsN; t++ {
		go func() {
			for i := 0; i < perThread; i++ {
				mu.Lock()
				count++
				mu.Unlock()
			}
			wg.Done()
		}()
	}
	wg.Wait()
	elapsed := time.Since(start).Nanoseconds()
	fmt.Printf("RESULT %d %d\n", count, elapsed)
}
