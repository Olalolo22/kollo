// Package test runs the real program and treats it badly.
package test

import (
	"bufio"
	"errors"
	"fmt"
	"io"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

// The program under test. safeguards_test.go sets KOLLO to a broken one.
var program = "../kollo"

func TestMain(m *testing.M) {
	if p := os.Getenv("KOLLO"); p != "" {
		program = p
	}
	program, _ = filepath.Abs(program)
	if out, err := exec.Command("make", "-s", "-C", "..", "kollo", "build/fakedisk.so").CombinedOutput(); err != nil {
		fmt.Fprintf(os.Stderr, "make: %v\n%s", err, out)
		os.Exit(1)
	}
	os.Exit(m.Run())
}

func setting(name string, otherwise int) int {
	if n, err := strconv.Atoi(os.Getenv(name)); err == nil {
		return n
	}
	return otherwise
}

// kollo is one running store and its folder.
type kollo struct {
	t       testing.TB
	addr    string
	dir     string
	logSize int
	disk    string // folder of the fake disk, or empty for the real one
	cmd     *exec.Cmd
	exited  chan struct{}
	said    *notes
	mayStop bool // stopping by itself is what this test expects
}

type notes struct {
	sync.Mutex
	strings.Builder
}

func (n *notes) Write(p []byte) (int, error) {
	n.Lock()
	defer n.Unlock()
	return n.Builder.Write(p)
}

func (n *notes) String() string {
	n.Lock()
	defer n.Unlock()
	return n.Builder.String()
}

var nextPort = atomic.Int64{}

// freeAddr stays below the ports Linux hands out to clients. It knocks to see
// if anyone is there. Opening the port to find out would keep it busy for a
// moment, just when kollo wants it.
func freeAddr() string {
	for {
		addr := fmt.Sprintf("127.0.0.1:%d", 10000+(int64(os.Getpid())*97+nextPort.Add(1))%20000)
		c, err := net.Dial("tcp", addr)
		if err != nil {
			return addr
		}
		c.Close()
	}
}

// newKollo prepares a store but doesn't start it.
func newKollo(t testing.TB, dir string) *kollo {
	k := &kollo{t: t, addr: freeAddr(), dir: dir, logSize: 64 << 20, said: new(notes)}
	t.Cleanup(k.kill)
	return k
}

func (k *kollo) start() {
	_, port, _ := net.SplitHostPort(k.addr)
	k.cmd = exec.Command(program, "--port", port, "--dir", k.dir, "--log-size", strconv.Itoa(k.logSize))
	k.cmd.Stderr = k.said
	if k.disk != "" {
		so, _ := filepath.Abs("../build/fakedisk.so")
		k.cmd.Env = append(os.Environ(), "LD_PRELOAD="+so, "FAKEDISK="+k.disk)
	}
	if err := k.cmd.Start(); err != nil {
		k.t.Fatal(err)
	}
	k.exited = make(chan struct{})
	go func(c *exec.Cmd, done chan struct{}) { c.Wait(); close(done) }(k.cmd, k.exited)
}

// kill is kill -9. It returns once the program is gone. If it was gone
// already, that's a crash nobody asked for.
func (k *kollo) kill() {
	if k.cmd == nil {
		return
	}
	if !k.running() && !k.mayStop {
		k.t.Errorf("it stopped by itself: %s", k.said)
	}
	k.cmd.Process.Kill()
	<-k.exited
	k.cmd = nil
}

func (k *kollo) running() bool {
	select {
	case <-k.exited:
		return false
	default:
		return true
	}
}

// ready waits until the store answers, or reports why it never will.
func (k *kollo) ready() error {
	for end := time.Now().Add(20 * time.Second); time.Now().Before(end); time.Sleep(time.Millisecond) {
		if !k.running() {
			return fmt.Errorf("it stopped: %s", k.said)
		}
		if c, err := dial(k.addr); err == nil {
			r, err := c.do("PING")
			c.Close()
			if err == nil && r.text == "+PONG" {
				return nil
			}
		}
	}
	return errors.New("not ready after 20 seconds")
}

func (k *kollo) startAndWait() {
	k.t.Helper()
	k.start()
	if err := k.ready(); err != nil {
		k.t.Fatal(err)
	}
}

func (k *kollo) dial() *client {
	k.t.Helper()
	c, err := dial(k.addr)
	if err != nil {
		k.t.Fatal(err)
	}
	k.t.Cleanup(func() { c.Close() })
	return c
}

// reply is one answer. For lines, text is the whole line including its first
// character: "+OK", ":5", "-ERR ...". Nothing comes back as "$-1" or "*-1".
type reply struct {
	text string
	bulk bool // text is a value, not a line
	list []reply
}

func (r reply) String() string {
	switch {
	case r.bulk:
		return strconv.Quote(r.text)
	case r.list != nil:
		return fmt.Sprint(r.list)
	}
	return r.text
}

// number reads the reply as a number, or -1 if it isn't one.
func (r reply) number() int64 {
	n, err := strconv.ParseInt(strings.TrimPrefix(r.text, ":"), 10, 64)
	if err != nil {
		return -1
	}
	return n
}

func readReply(r *bufio.Reader) (reply, error) {
	line, err := r.ReadString('\n')
	if err != nil {
		return reply{}, err
	}
	line = strings.TrimSuffix(line, "\r\n")
	if line == "" {
		return reply{}, errors.New("empty reply")
	}
	n, _ := strconv.Atoi(line[1:])
	switch {
	case line[0] == '$' && n >= 0:
		b := make([]byte, n+2)
		_, err := io.ReadFull(r, b)
		return reply{text: string(b[:n]), bulk: true}, err
	case line[0] == '*' && n >= 0:
		list := make([]reply, n)
		for i := range list {
			if list[i], err = readReply(r); err != nil {
				return reply{}, err
			}
		}
		return reply{list: list}, nil
	}
	return reply{text: line}, nil
}

// client is a bare connection, so that nothing is ever retried behind our back.
type client struct {
	net.Conn
	r *bufio.Reader
}

func dial(addr string) (*client, error) {
	c, err := net.DialTimeout("tcp", addr, time.Second)
	if err != nil {
		return nil, err
	}
	c.SetDeadline(time.Now().Add(time.Minute))
	return &client{c, bufio.NewReader(c)}, nil
}

func encode(words ...string) string {
	var b strings.Builder
	fmt.Fprintf(&b, "*%d\r\n", len(words))
	for _, w := range words {
		fmt.Fprintf(&b, "$%d\r\n%s\r\n", len(w), w)
	}
	return b.String()
}

func (c *client) do(words ...string) (reply, error) {
	if _, err := io.WriteString(c, encode(words...)); err != nil {
		return reply{}, err
	}
	return readReply(c.r)
}

// want runs a command that has to give exactly this answer.
func (c *client) want(t testing.TB, answer string, words ...string) {
	t.Helper()
	r, err := c.do(words...)
	if err != nil {
		t.Fatalf("%q: %v", words, err)
	}
	if r.String() != answer {
		t.Fatalf("%q: got %s, want %s", words, r, answer)
	}
}
