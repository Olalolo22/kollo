package test

import (
	"fmt"
	"io"
	"math/rand/v2"
	"strconv"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

// TestKill is kill -9 at full speed on the real disk, with nothing in between.
// Each visitor adds to its own two keys and remembers the last answer it got.
func TestKill(t *testing.T) {
	kills := setting("KILLS", 10)
	k := newKollo(t, t.TempDir())
	k.logSize = 1 << 20 // small enough that tidying is often caught in the act
	k.startAndWait()

	var told, asked [24]atomic.Int64
	var stop atomic.Bool
	var wg sync.WaitGroup
	for me := range told {
		wg.Go(func() {
			a, b := fmt.Sprintf("a%d", me), fmt.Sprintf("b%d", me)
			for !stop.Load() {
				c, err := dial(k.addr)
				if err != nil {
					time.Sleep(time.Millisecond)
					continue
				}
				for !stop.Load() {
					// No answer means we can't know whether it counted.
					asked[me].Add(1)
					var r reply
					if _, err = c.do("MULTI"); err == nil {
						if _, err = c.do("INCRBY", a, "1"); err == nil {
							if _, err = c.do("INCRBY", b, "1"); err == nil {
								r, err = c.do("EXEC")
							}
						}
					}
					if err != nil {
						break
					}
					if len(r.list) == 2 {
						told[me].Store(r.list[0].number())
					}
				}
				c.Close()
			}
		})
	}
	for range kills {
		time.Sleep(time.Duration(50+rand.IntN(300)) * time.Millisecond)
		k.kill()
		k.startAndWait()
	}
	time.Sleep(50 * time.Millisecond)
	stop.Store(true)
	wg.Wait()
	k.kill()
	k.startAndWait()

	c := k.dial()
	var total int64
	for me := range told {
		a, _ := c.do("GET", fmt.Sprintf("a%d", me))
		b, _ := c.do("GET", fmt.Sprintf("b%d", me))
		got := a.number()
		if a.String() != b.String() {
			t.Errorf("visitor %d: half a transaction, %v and %v", me, a, b)
		}
		if got < told[me].Load() || got > asked[me].Load() {
			t.Errorf("visitor %d: told %d, asked for %d, stored %d", me, told[me].Load(), asked[me].Load(), got)
		}
		total += got
	}
	t.Logf("%d kills, %d transactions, none lost, none halved", kills, total)
}

// TestNeverForgetsWhileLoading asks for a key that exists, over and over,
// while kollo starts. "Loading" is fine. "No such key" would be a lie, and
// shorrt would turn it into a 404.
func TestNeverForgetsWhileLoading(t *testing.T) {
	k := newKollo(t, t.TempDir())
	k.logSize = 32 << 20
	k.startAndWait()
	c := k.dial()
	const keys = 300000
	go func() {
		w := make([]byte, 0, 1<<20)
		for i := range keys {
			w = append(w, encode("SET", "key:"+strconv.Itoa(i), "value")...)
			if len(w) > 1<<19 || i == keys-1 {
				c.Write(w)
				w = w[:0]
			}
		}
	}()
	for range keys {
		if r, err := readReply(c.r); err != nil || r.text != "+OK" {
			t.Fatalf("%v, %v, %s", r, err, k.said)
		}
	}
	k.kill()

	loading, starts := 0, setting("STARTS", 8)
	for range starts {
		answers := 0
		k.start()
		for end := time.Now().Add(10 * time.Second); answers < 100; {
			if time.Now().After(end) {
				t.Fatalf("still loading after 10 seconds: %s", k.said)
			}
			c, err := dial(k.addr)
			if err != nil {
				continue
			}
			for answers < 100 {
				// A transaction has to work out whole or not at all, also when
				// loading ends half way through it. The commands go out one by
				// one, so that it can.
				ask := [][]string{{"GET", "key:" + strconv.Itoa(rand.IntN(keys))}, {"MULTI"}}
				for i := range 8 {
					ask = append(ask, []string{"INCRBY", fmt.Sprintf("part:%d", i), "1"})
				}
				ask = append(ask, []string{"EXEC"})
				for _, words := range ask {
					io.WriteString(c, encode(words...))
				}
				for i := range ask {
					r, err := readReply(c.r)
					if err != nil {
						t.Fatalf("%v, %s", err, k.said)
					}
					if i > 0 {
						continue
					}
					switch r.String() {
					case `"value"`:
						answers++
					case "-LOADING kollo is loading the dataset in memory":
						loading++
					default:
						t.Fatalf("while loading, kollo said %v", r)
					}
				}
			}
			first, _ := c.do("GET", "part:0")
			for i := range 8 {
				if r, _ := c.do("GET", fmt.Sprintf("part:%d", i)); r.String() != first.String() {
					t.Fatalf("half a transaction got in while loading: %v and %v", first, r)
				}
			}
			c.Close()
		}
		k.kill()
	}
	if loading == 0 {
		t.Fatal("never caught it loading, so this proved nothing")
	}
	t.Logf("%d starts, told %d times to wait, never told a lie", starts, loading)
}
