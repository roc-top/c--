package main

import (
	"os"
	"runtime"
	"sync"
)

func main() {
	runtime.GOMAXPROCS(4)
	for i := 0; i < 200000; i++ {
		var wg sync.WaitGroup
		wg.Add(1)
		var got int
		go func() {
			got = i
			wg.Done()
		}()
		wg.Wait()
		if got != i {
			os.Exit(1)
		}
	}
}
