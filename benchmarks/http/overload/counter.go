// One goroutine per key, with the same two waiting slots as the Aether worker.
package main

import (
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"strconv"
	"time"
)

type update struct {
	add   int // 0 reads, 1 adds with arithmetic, 2 adds without it
	reply chan string
}

func counter(inbox <-chan update) {
	var count int32
	for u := range inbox {
		if u.add != 0 {
			count++
		}
		value := count
		if u.add == 1 {
			for i := int32(0); i < 150000; i++ {
				value = (value*31 + i) % 65521
			}
		}
		u.reply <- fmt.Sprintf("%d:%d", count, value)
	}
}

func main() {
	var workers [8]chan update
	for i := range workers {
		workers[i] = make(chan update, 2)
		go counter(workers[i])
	}
	handle := func(w http.ResponseWriter, r *http.Request) {
		body, err := io.ReadAll(io.LimitReader(r.Body, 16))
		key, parseErr := strconv.Atoi(string(body))
		if err != nil || parseErr != nil || key < 0 || key >= len(workers) {
			w.WriteHeader(400)
			return
		}
		reply := make(chan string, 1)
		add := 0
		switch r.URL.Path {
		case "/add":
			add = 1
		case "/increment":
			add = 2
		}
		select {
		case workers[key] <- update{add, reply}:
			select {
			case s := <-reply:
				io.WriteString(w, s)
			case <-time.After(5 * time.Second):
				w.WriteHeader(503)
				io.WriteString(w, "timeout")
			}
		default:
			w.WriteHeader(429)
			io.WriteString(w, "full")
		}
	}
	mux := http.NewServeMux()
	mux.HandleFunc("POST /add", handle)
	mux.HandleFunc("POST /increment", handle)
	mux.HandleFunc("POST /read", handle)
	ln, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		log.Fatal(err)
	}
	fmt.Println("READY", ln.Addr().(*net.TCPAddr).Port)
	srv := http.Server{Handler: mux, IdleTimeout: 30 * time.Second}
	log.Fatal(srv.Serve(ln))
}
