package main

import (
	"runtime"
	"time"
)

func main() {
	runtime.GOMAXPROCS(2)
	const waiters = 256
	done := make(chan struct{}, waiters)
	release := make([]chan struct{}, waiters)
	for i := 0; i < waiters; i++ {
		release[i] = make(chan struct{})
		go func(ch chan struct{}) {
			<-ch
			done <- struct{}{}
		}(release[i])
	}
	time.Sleep(200 * time.Millisecond)
	start := time.Now()
	for time.Since(start) < 3*time.Second {
		time.Sleep(50 * time.Millisecond)
	}
	for i := 0; i < waiters; i++ {
		close(release[i])
	}
	for i := 0; i < waiters; i++ {
		<-done
	}
}
