package test

import (
	"fmt"
	"io"
	"math/rand/v2"
	"os/exec"
	"strings"
	"testing"
	"time"
)

// TestSameAsRedis sends the same random commands to kollo and to a real Redis
// and compares every answer. Several clients take turns, so that WATCH has
// something to notice.
func TestSameAsRedis(t *testing.T) {
	if _, err := exec.LookPath("redis-server"); err != nil {
		t.Skip("needs redis-server installed")
	}
	k := newKollo(t, t.TempDir())
	k.startAndWait()
	real := freeAddr()
	redis := exec.Command("redis-server", "--port", real[strings.LastIndex(real, ":")+1:], "--save", "", "--dir", t.TempDir())
	if err := redis.Start(); err != nil {
		t.Fatal(err)
	}
	defer func() { redis.Process.Kill(); redis.Wait() }()
	for end := time.Now().Add(10 * time.Second); time.Now().Before(end); time.Sleep(5 * time.Millisecond) {
		if c, err := dial(real); err == nil {
			c.Close()
			break
		}
	}

	r := rand.New(rand.NewPCG(uint64(time.Now().UnixNano()), 1))
	pick := func(from ...string) string { return from[r.IntN(len(from))] }
	key := func() string { return fmt.Sprintf("k%d", r.IntN(6)) }
	number := func() string {
		return pick("1", "-1", "0", "7", "100", "9223372036854775807", "-9223372036854775808",
			"9223372036854775808", "-9223372036854775809", "18446744073709551617", "+1", " 1", "1 ", "01", "-0", "-", "",
			"1.5", "abc", fmt.Sprint(r.Int64()))
	}
	value := func() string {
		return pick(number(), number(), "hello", "", "a\r\nb", "\x00\xff", strings.Repeat("x", 300))
	}
	command := func() []string {
		switch r.IntN(16) {
		case 0:
			return []string{"PING"}
		case 1:
			return []string{pick("ping", "PiNg"), value()}
		case 2, 3, 4:
			return []string{"GET", key()}
		case 5, 6:
			return []string{pick("SET", "set"), key(), value()}
		case 7:
			return []string{"SET", key(), value(), pick("NX", "nx", "Nx")}
		case 8, 9, 10:
			return []string{"INCRBY", key(), number()}
		case 11:
			return []string{"WATCH", key(), key()}
		case 12:
			return []string{"MULTI"}
		case 13, 14:
			return []string{"EXEC"}
		}
		if r.IntN(3) > 0 {
			return []string{"UNWATCH"}
		}
		all := [][]string{{"GET"}, {"GET", "a", "b"}, {"SET", "a"}, {"INCRBY", "a"}, {"INCRBY", "a", "1", "2"}, {"WATCH"},
			{"EXEC", "x"}, {"MULTI", "x"}, {"UNWATCH", "x"}, {"PING", "a", "b"}}
		return all[r.IntN(len(all))]
	}

	type pair struct{ kollo, redis *client }
	var clients []pair
	for range 4 {
		a, err := dial(k.addr)
		if err != nil {
			t.Fatal(err)
		}
		b, err := dial(real)
		if err != nil {
			t.Fatal(err)
		}
		defer a.Close()
		defer b.Close()
		a.SetDeadline(time.Now().Add(time.Hour))
		b.SetDeadline(time.Now().Add(time.Hour))
		clients = append(clients, pair{a, b})
	}
	total := setting("COMMANDS", 40000)
	var history []string
	for done := 0; done < total; {
		who := r.IntN(len(clients))
		c := clients[who]
		// Sometimes one command, sometimes a handful in one go.
		var sent strings.Builder
		n := 1 + r.IntN(4)*r.IntN(4)
		var cmds [][]string
		for range n {
			cmd := command()
			cmds = append(cmds, cmd)
			sent.WriteString(encode(cmd...))
		}
		io.WriteString(c.kollo, sent.String())
		io.WriteString(c.redis, sent.String())
		for _, cmd := range cmds {
			mine, err := readReply(c.kollo.r)
			if err != nil {
				t.Fatalf("%q: %v", cmd, err)
			}
			theirs, err := readReply(c.redis.r)
			if err != nil {
				t.Fatalf("%q: redis: %v", cmd, err)
			}
			history = append(history, fmt.Sprintf("client %d: %q -> %v", who, cmd, theirs))
			if mine.String() != theirs.String() {
				t.Fatalf("kollo answered %v, Redis answered %v, after:\n%s", mine, theirs,
					strings.Join(history[max(0, len(history)-25):], "\n"))
			}
			done++
		}
	}
	t.Logf("%d commands, every answer the same", total)
}
