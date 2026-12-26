package test

import (
	"bytes"
	"fmt"
	"io"
	"math/rand/v2"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func touch(t testing.TB, k *kollo, name string) {
	t.Helper()
	if err := os.WriteFile(filepath.Join(k.disk, name), []byte("1"), 0o644); err != nil {
		t.Fatal(err)
	}
}

// When a flush fails, Linux may throw the data away and report success the
// next time. So kollo must not say OK, must not try again, and must not carry
// on with a memory that is ahead of the disk.
func TestDyingDisk(t *testing.T) {
	k := newKollo(t, t.TempDir())
	k.disk = newFakeDisk(t)
	k.logSize = powerLogSize
	k.startAndWait()
	var rec record
	c := k.dial()
	c.want(t, "+OK", "SET", "a", "1")
	touch(t, k, "broken")
	k.mayStop = true
	if r, err := c.do("SET", "a", "2"); err == nil {
		t.Fatalf("the flush failed and kollo said %v", r)
	}
	select {
	case <-k.exited:
	case <-time.After(5 * time.Second):
		t.Fatal("still running after a failed flush")
	}
	if !strings.Contains(k.said.String(), "stopping") {
		t.Errorf("it didn't say why it stopped: %s", k.said)
	}

	// The disk is replaced and kollo starts again. It may well find the
	// second write, because the system still has it in memory. That's fine,
	// but then it has to put it on disk before it tells anyone.
	rec.collect(t, k)
	os.Remove(filepath.Join(k.disk, "broken"))
	k.startAndWait()
	c = k.dial()
	r, err := c.do("GET", "a")
	if err != nil {
		t.Fatal(err)
	}
	k.kill()
	rec.collect(t, k)
	d := newDisk(nil)
	for _, l := range rec.lines {
		d.apply(l)
	}
	files := d.after(rand.New(rand.NewPCG(1, 1)), 0)
	if err := inspect(t, files, facts{"a": r.number()}, facts{}); err != nil {
		t.Fatalf("after a failed flush, a restart and a power cut: %v", err)
	}
}

// A full disk is not a disaster. Reads go on, writes are refused without
// changing anything, and when there is room again so is everything else.
func TestFullDisk(t *testing.T) {
	k := newKollo(t, t.TempDir())
	k.disk = newFakeDisk(t)
	k.logSize = powerLogSize
	k.startAndWait()
	c := k.dial()
	touch(t, k, "full")
	big := strings.Repeat("x", 1000)
	last := -1
	for i := 0; ; i++ {
		r, err := c.do("SET", "n", fmt.Sprint(i, big))
		if err != nil {
			t.Fatalf("after %d writes: %v, %s", i, err, k.said)
		}
		if strings.HasPrefix(r.text, "-MISCONF") {
			break
		}
		if r.text != "+OK" {
			t.Fatal(r)
		}
		if last = i; i > 1000 {
			t.Fatal("the disk is full and kollo hasn't noticed")
		}
	}
	full := "-MISCONF the disk is full, so nothing was changed"
	c.want(t, fmt.Sprintf("%q", fmt.Sprint(last, big)), "GET", "n")
	c.want(t, "+OK", "MULTI")
	c.want(t, "+QUEUED", "INCRBY", "left", "1")
	c.want(t, "+QUEUED", "SET", "right", big)
	c.want(t, full, "EXEC")
	c.want(t, "$-1", "GET", "left")
	c.want(t, "-ERR EXEC without MULTI", "EXEC")

	os.Remove(filepath.Join(k.disk, "full"))
	for end := time.Now().Add(10 * time.Second); ; time.Sleep(20 * time.Millisecond) {
		if r, err := c.do("SET", "n", big); err != nil {
			t.Fatal(err)
		} else if r.text == "+OK" {
			break
		} else if time.Now().After(end) {
			t.Fatalf("there is room again, but it still says %v", r)
		}
	}
	k.kill()
	k.startAndWait()
	k.dial().want(t, fmt.Sprintf("%q", big), "GET", "n")
}

// One flipped bit in something that was once safely on disk. kollo may refuse
// to start, or start without the very last write (from the outside, that one
// looks just like an unfinished one). It may never start with the wrong data
// and say nothing.
func TestDamagedFiles(t *testing.T) {
	k := newKollo(t, t.TempDir())
	k.logSize = 8 << 10
	k.startAndWait()
	c := k.dial()
	const writes = 700
	for i := 1; i <= writes; i++ {
		c.want(t, "+OK", "SET", fmt.Sprintf("key%d", i%50), fmt.Sprint(i))
	}
	time.Sleep(100 * time.Millisecond) // let the tidier finish what it's doing
	k.kill()
	files := map[string][]byte{}
	names, _ := os.ReadDir(k.dir)
	kinds := map[string]int{}
	for _, f := range names {
		b, _ := os.ReadFile(filepath.Join(k.dir, f.Name()))
		files[f.Name()] = b
		kinds[f.Name()[:4]]++
	}
	if kinds["snap"] != 1 || kinds["log-"] < 2 {
		t.Fatalf("not the mix of files this test needs: %v", kinds)
	}
	newest := "" // the last log with something in it
	for _, f := range names {
		if b := bytes.TrimRight(files[f.Name()], "\x00"); f.Name()[:4] == "log-" && len(b) > 64 {
			newest = f.Name()
		}
	}
	refused, unharmed, short := 0, 0, 0
	for i := range setting("DAMAGE", 250) {
		hurt := map[string][]byte{}
		for name, b := range files {
			hurt[name] = b
		}
		name := names[rand.IntN(len(names))].Name()
		b := bytes.Clone(files[name])
		used := len(bytes.TrimRight(b, "\x00"))
		at := rand.IntN(used)
		if i%5 == 0 { // aim for the very last frame
			name = newest
			b = bytes.Clone(files[name])
			used = len(bytes.TrimRight(b, "\x00"))
			at = used - 1 - rand.IntN(24)
		}
		b[at] ^= 1 << rand.IntN(8)
		hurt[name] = b

		k := newKollo(t, writeFiles(t, hurt))
		k.logSize = 8 << 10
		k.mayStop = true
		k.start()
		if err := k.ready(); err != nil {
			refused++
			if !strings.Contains(k.said.String(), "can't start") {
				t.Fatalf("%s, byte %d: %v", name, at, err)
			}
			continue
		}
		c := k.dial()
		wrong := 0
		for i := writes - 49; i <= writes; i++ {
			r, err := c.do("GET", fmt.Sprintf("key%d", i%50))
			if err != nil {
				t.Fatal(err)
			}
			if r.number() != int64(i) {
				wrong++
				if i != writes || r.number() != int64(i-50) {
					t.Fatalf("%s, byte %d: key%d is %v, and kollo didn't mind", name, at, i%50, r)
				}
			}
		}
		if wrong > 0 {
			short++
		} else {
			unharmed++
		}
		k.kill()
	}
	t.Logf("one bit flipped: refused to start %d times, last write dropped %d, no harm done %d", refused, short, unharmed)
}

// The disk quietly gets one bit wrong. Memory still has it right, so kollo
// carries on, but it must notice before it throws the logs away: a tidy
// snapshot made from a damaged log would bury the loss for good.
func TestTidyingNoticesDamage(t *testing.T) {
	k := newKollo(t, t.TempDir())
	k.disk = newFakeDisk(t)
	k.logSize = 8 << 10
	k.startAndWait()
	c := k.dial()
	for i := range 600 {
		if i == 20 {
			touch(t, k, "rot")
		}
		c.want(t, "+OK", "SET", fmt.Sprintf("key%d", i), "value")
	}
	time.Sleep(200 * time.Millisecond)
	if !strings.Contains(k.said.String(), "tidying failed, keeping every file") {
		t.Errorf("it never noticed: %s", k.said)
	}
	for i := range 600 {
		c.want(t, `"value"`, "GET", fmt.Sprintf("key%d", i))
	}
	k.kill()
	k.mayStop = true
	k.start()
	if err := k.ready(); err == nil {
		t.Error("it started again as if nothing had happened")
	}
}

func TestOneKolloPerFolder(t *testing.T) {
	k := newKollo(t, t.TempDir())
	k.startAndWait()
	second := newKollo(t, k.dir)
	second.mayStop = true
	second.start()
	if err := second.ready(); err == nil || !strings.Contains(second.said.String(), "already using") {
		t.Fatalf("two kollos in the same folder: %v", err)
	}
	k.dial().want(t, "+PONG", "PING")
}

// A polite stop finishes what was accepted.
func TestStop(t *testing.T) {
	k := newKollo(t, t.TempDir())
	k.startAndWait()
	k.dial().want(t, "+OK", "SET", "a", "1")
	k.mayStop = true
	k.cmd.Process.Signal(os.Interrupt)
	<-k.exited
	if code := k.cmd.ProcessState.ExitCode(); code != 0 {
		t.Fatalf("exit code %d: %s", code, k.said)
	}
	k.startAndWait()
	k.dial().want(t, `"1"`, "GET", "a")
}

// Clients that don't follow the rules get an error or a closed door. Nobody
// else should notice.
func TestRudeClients(t *testing.T) {
	k := newKollo(t, t.TempDir())
	k.startAndWait()
	good := k.dial()
	good.want(t, "+OK", "SET", "a", "1")

	for _, c := range []struct{ send, want string }{
		{"PING\r\n", "+PONG\r\n"},
		{"  get   a \r\n\r\n\nPING\n", "$1\r\n1\r\n+PONG\r\n"},
		{"*0\r\n*-1\r\nPING\r\n", "+PONG\r\n"},
		{"GET \"a\r\n", "-ERR Protocol error"},
		{"*x\r\n", "-ERR Protocol error: invalid multibulk length\r\n"},
		{"*99999999\r\n", "-ERR Protocol error: invalid multibulk length\r\n"},
		{"*1\r\nPING\r\n", "-ERR Protocol error: expected '$'"},
		{"*2\r\n$3\r\nGET\r\n$-1\r\n", "-ERR Protocol error: invalid bulk length\r\n"},
		{"*2\r\n$3\r\nGET\r\n$9999999999\r\n", "-ERR Protocol error: invalid bulk length\r\n"},
		{"*1\r\n$4\r\nPINGPONG\r\n", "-ERR Protocol error"},
		{strings.Repeat("x", 64<<10), "-ERR Protocol error: too big inline request\r\n"},
		{encode("FLUSHALL") + encode("PING"), "-ERR unknown command"},
		{encode("SET", "a", "1", "EX"), "-ERR syntax error"},
		{encode("SET", "a", "1", "EX", "5"), "-ERR syntax error"},
	} {
		x := k.dial()
		go io.WriteString(x, c.send)
		got := make([]byte, len(c.want))
		if _, err := io.ReadFull(x, got); err != nil || string(got) != c.want {
			t.Errorf("%.40q: got %q (%v), want %q", c.send, got, err, c.want)
		}
		x.Close()
	}

	// Noise, half commands and slammed doors.
	r := rand.New(rand.NewPCG(uint64(time.Now().UnixNano()), 2))
	valid := encode("MULTI") + encode("SET", "a", "1") + encode("WATCH", "a") + encode("EXEC") + encode("GET", "a")
	for range 300 {
		x, err := dial(k.addr)
		if err != nil {
			t.Fatal(err)
		}
		b := []byte(strings.Repeat(valid, 1+r.IntN(20)))
		for range r.IntN(4) {
			b[r.IntN(len(b))] = byte(r.IntN(256))
		}
		x.Write(b[:r.IntN(len(b))])
		x.Close()
	}

	// Someone who asks for a lot and never reads the answers.
	good.want(t, "+OK", "SET", "big", strings.Repeat("x", 500000))
	lazy := k.dial()
	lazy.SetWriteDeadline(time.Now().Add(300 * time.Millisecond))
	io.WriteString(lazy, strings.Repeat(encode("GET", "big"), 100000))
	good.want(t, "+PONG", "PING")
	if kb := memory(t, k); kb > 200<<10 {
		t.Errorf("a client that doesn't read cost %d MB", kb>>10)
	}

	// One byte at a time still works.
	slow := k.dial()
	for _, b := range []byte(encode("GET", "a")) {
		slow.Write([]byte{b})
	}
	if r, err := readReply(slow.r); err != nil || r.String() != `"1"` {
		t.Errorf("one byte at a time: %v, %v", r, err)
	}
	if !k.running() {
		t.Fatalf("it stopped: %s", k.said)
	}
}

// memory is how many KB the store is using.
func memory(t testing.TB, k *kollo) (kb int) {
	b, err := os.ReadFile(fmt.Sprintf("/proc/%d/status", k.cmd.Process.Pid))
	if err != nil {
		t.Skip("needs /proc")
	}
	_, after, _ := strings.Cut(string(b), "VmRSS:")
	fmt.Sscan(after, &kb)
	return kb
}
