// Go idle probe for Brook's EPOLLET support. Go's netpoller registers every
// fd EPOLLIN|EPOLLOUT|EPOLLRDHUP|EPOLLET and blocks in epoll_wait(-1) when
// idle, so a re-reported EPOLLOUT turns an idle program into a busy loop.
// Holds a connected AF_UNIX pair and a TCP loopback connection with parked
// readers, measures idle CPU, then checks that data still wakes the readers.
// Prints GO_IDLE lines, GO_IDLE_OK or GO_IDLE_FAIL, then GO_DONE.
//
// Build: CGO_ENABLED=0 go build -trimpath -o GOIDLE.ELF main.go
package main

import (
	"fmt"
	"net"
	"os"
	"syscall"
	"time"
)

func cpuSeconds() float64 {
	var ru syscall.Rusage
	syscall.Getrusage(syscall.RUSAGE_SELF, &ru)
	return float64(ru.Utime.Sec+ru.Stime.Sec) + float64(ru.Utime.Usec+ru.Stime.Usec)/1e6
}

func reader(c net.Conn, want int, done chan<- bool) {
	buf := make([]byte, 16)
	n, err := c.Read(buf)
	done <- err == nil && n == want
}

func main() {
	ok := run()
	if ok {
		fmt.Println("GO_IDLE_OK")
	} else {
		fmt.Println("GO_IDLE_FAIL")
	}
	fmt.Println("GO_DONE")
}

func run() bool {
	fds, err := syscall.Socketpair(syscall.AF_UNIX, syscall.SOCK_STREAM, 0)
	if err != nil {
		fmt.Println("GO_IDLE socketpair", err)
		return false
	}
	a, _ := net.FileConn(os.NewFile(uintptr(fds[0]), "a"))
	b, _ := net.FileConn(os.NewFile(uintptr(fds[1]), "b"))
	unixDone := make(chan bool, 1)
	go reader(b, 4, unixDone)

	var tcpServer net.Conn
	tcpDone := make(chan bool, 1)
	if l, err := net.Listen("tcp", "127.0.0.1:0"); err == nil {
		accepted := make(chan net.Conn, 1)
		go func() { c, _ := l.Accept(); accepted <- c }()
		if c, err := net.DialTimeout("tcp", l.Addr().String(), 5*time.Second); err == nil {
			select {
			case tcpServer = <-accepted:
				go reader(c, 5, tcpDone)
			case <-time.After(5 * time.Second):
			}
		}
	}
	fmt.Println("GO_IDLE tcp_loopback=", tcpServer != nil)
	time.Sleep(200 * time.Millisecond)
	cpu0, t0 := cpuSeconds(), time.Now()
	time.Sleep(3 * time.Second)
	cpu, wall := cpuSeconds()-cpu0, time.Since(t0).Seconds()
	pct := 100 * cpu / wall
	fmt.Printf("GO_IDLE cpu=%.3fs wall=%.3fs cpu_pct=%.1f\n", cpu, wall, pct)
	a.Write([]byte("ping"))
	wait := func(ch chan bool) bool {
		select {
		case v := <-ch:
			return v
		case <-time.After(2 * time.Second):
			return false
		}
	}
	unixOK, tcpOK := wait(unixDone), true
	if tcpServer != nil {
		tcpServer.Write([]byte("pong!"))
		tcpOK = wait(tcpDone)
	}
	fmt.Println("GO_IDLE unix_wake=", unixOK, "tcp_wake=", tcpOK)
	return pct < 10 && unixOK && tcpOK
}
