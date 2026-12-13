package main

import (
	"flag"
	"fmt"
	"math/rand/v2"
	"net"
	"os"
	"strconv"
	"sync"
	"time"
)

// Must match port_num in papas.cpp.
const serverPort = 5000

const (
	minPayload  = 100                    // bytes
	maxPayload  = 400                    // bytes
	minInterval = 250 * time.Millisecond // 4 sends per second
	maxInterval = 500 * time.Millisecond // 2 sends per second
)

// randBetween returns a uniformly random value in [lo, hi].
func randBetween[T ~int | ~int64](lo, hi T) T {
	return lo + T(rand.Int64N(int64(hi-lo)+1))
}

func simulateClient(id int, serverAddr string, wg *sync.WaitGroup) {
	defer wg.Done()

	// Stagger initial connection to avoid instant ramp-up shock (or remove to test bursts)
	time.Sleep(time.Duration(rand.IntN(5000)) * time.Millisecond)

	conn, err := net.Dial("tcp", serverAddr)
	if err != nil {
		fmt.Fprintf(os.Stderr, "client %d connect error: %v\n", id, err)
		return
	}
	defer conn.Close()

	buf := make([]byte, maxPayload)
	for {
		time.Sleep(randBetween(minInterval, maxInterval))

		payload := buf[:randBetween(minPayload, maxPayload)]
		for i := range payload {
			payload[i] = byte(rand.Uint32())
		}

		if _, err := conn.Write(payload); err != nil {
			fmt.Fprintf(os.Stderr, "client %d write error: %v\n", id, err)
			return
		}
	}
}

func main() {
	n := flag.Int("n", 1, "number of generated clients")
	host := flag.String("h", "", "server IP address (port is fixed at "+strconv.Itoa(serverPort)+")")
	flag.Parse()

	if *host == "" || *n < 1 {
		fmt.Fprintln(os.Stderr, "usage: papas_client -n <clients> -h <server ip>")
		flag.PrintDefaults()
		os.Exit(2)
	}

	serverAddr := net.JoinHostPort(*host, strconv.Itoa(serverPort))
	fmt.Printf("starting %d clients against %s\n", *n, serverAddr)

	var wg sync.WaitGroup
	for i := 0; i < *n; i++ {
		wg.Add(1)
		go simulateClient(i, serverAddr, &wg)
	}
	wg.Wait()
}
