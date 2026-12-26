package test

import (
	"bufio"
	"bytes"
	"fmt"
	"io"
	"maps"
	"math/rand/v2"
	"net"
	"os"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

// Every value in these tests only ever goes up. So "you told me it was 7"
// means: from now on, for ever, it is at least 7.
type facts map[string]int64

func (f facts) add(key string, n int64) { f[key] = max(f[key], n) }

// session is one connection, and for each command on it, what the answer
// tells us.
type session struct {
	*client
	mu    sync.Mutex
	learn []func(reply, facts)
}

type crowd struct {
	sync.Mutex
	sessions map[uint32]*session // by the client's port
	issued   facts               // the highest value anyone asked for
	taken    sync.Map            // which steps of the careful counters were claimed
	clashes  atomic.Int64        // how often two visitors claimed the same step
}

func (w *crowd) dial(addr string) (*session, error) {
	c, err := dial(addr)
	if err != nil {
		return nil, err
	}
	w.Lock()
	defer w.Unlock()
	port := uint32(c.LocalAddr().(*net.TCPAddr).Port)
	if w.sessions[port] != nil {
		c.Close()
		return nil, fmt.Errorf("port %d was used before", port)
	}
	s := &session{client: c}
	w.sessions[port] = s
	return s, nil
}

func (w *crowd) issue(key string, n int64) {
	w.Lock()
	w.issued.add(key, n)
	w.Unlock()
}

// ask sends some commands in one go and returns the last answer.
func (s *session) ask(learn func(reply, facts), cmds ...[]string) (r reply, err error) {
	var b bytes.Buffer
	s.mu.Lock()
	for i, c := range cmds {
		b.WriteString(encode(c...))
		if i < len(cmds)-1 {
			s.learn = append(s.learn, nil)
		} else {
			s.learn = append(s.learn, learn)
		}
	}
	s.mu.Unlock()
	if _, err = s.Write(b.Bytes()); err != nil {
		return
	}
	for range cmds {
		if r, err = readReply(s.r); err != nil {
			return
		}
	}
	return
}

// The things visitors do. Each returns an error only if the connection died.
var visits = []func(w *crowd, s *session, me int, n int64) error{
	// Two keys that always change together.
	func(w *crowd, s *session, me int, n int64) error {
		a, b, v := fmt.Sprintf("left:%d", me), fmt.Sprintf("right:%d", me), strconv.FormatInt(n, 10)
		w.issue(a, n)
		w.issue(b, n)
		_, err := s.ask(func(r reply, f facts) {
			if len(r.list) == 2 {
				f.add(a, n)
				f.add(b, n)
			}
		}, []string{"MULTI"}, []string{"SET", a, v}, []string{"SET", b, v}, []string{"EXEC"})
		return err
	},
	// A batch of clicks, the way shorrt sends them.
	func(w *crowd, s *session, me int, n int64) error {
		k := rand.IntN(5)
		a, b := fmt.Sprintf("left:clicks%d", k), fmt.Sprintf("right:clicks%d", k)
		_, err := s.ask(func(r reply, f facts) {
			if len(r.list) == 2 {
				f.add(a, r.list[0].number())
				f.add(b, r.list[1].number())
			}
		}, []string{"MULTI"}, []string{"INCRBY", a, "3"}, []string{"INCRBY", b, "3"}, []string{"EXEC"})
		return err
	},
	// A new link, then someone else trying to take the same code.
	func(w *crowd, s *session, me int, n int64) error {
		key := fmt.Sprintf("link:%d", n)
		w.issue(key, 1)
		learn := func(r reply, f facts) {
			if r.text == "+OK" || r.text == "$-1" {
				f.add(key, 1)
			}
		}
		if _, err := s.ask(learn, []string{"SET", key, "1", "NX"}); err != nil {
			return err
		}
		_, err := s.ask(learn, []string{"SET", key, "1", "nx"})
		return err
	},
	// Add one by hand, which only works if WATCH does.
	func(w *crowd, s *session, me int, n int64) error {
		key := fmt.Sprintf("careful:%d", rand.IntN(2))
		var was int64
		r, err := s.ask(func(r reply, f facts) {
			if r.bulk {
				f.add(key, r.number())
			}
		}, []string{"WATCH", key}, []string{"GET", key})
		if err != nil {
			return err
		}
		if r.bulk {
			was = r.number()
		} else if r.text != "$-1" {
			return nil // still loading
		}
		w.issue(key, was+1)
		r, err = s.ask(func(r reply, f facts) {
			if len(r.list) == 1 {
				f.add(key, was+1)
			}
		}, []string{"MULTI"}, []string{"SET", key, strconv.FormatInt(was+1, 10)}, []string{"EXEC"})
		if err == nil && len(r.list) == 1 {
			if _, twice := w.taken.LoadOrStore(key+"="+strconv.FormatInt(was+1, 10), true); twice {
				w.clashes.Add(1)
			}
		}
		return err
	},
	// Just looking. What a reader sees has to last as well.
	look, look, look, look,
}

func look(w *crowd, s *session, me int, n int64) error {
	keys := []string{fmt.Sprintf("left:%d", rand.IntN(16)), fmt.Sprintf("right:clicks%d", rand.IntN(5)),
		fmt.Sprintf("careful:%d", rand.IntN(2)), fmt.Sprintf("link:%d", n-int64(rand.IntN(50)))}
	key := keys[rand.IntN(len(keys))]
	_, err := s.ask(func(r reply, f facts) {
		if r.bulk {
			f.add(key, r.number())
		}
	}, []string{"GET", key})
	return err
}

// told is one fact and the line in the trace where it was said.
type told struct {
	line int
	key  string
	n    int64
}

// whatWasTold goes through everything kollo said and works out what each
// answer promised.
func (w *crowd) whatWasTold(t testing.TB, lines []line) []told {
	// Put each client's answers back together, and remember which line every
	// byte came from.
	type stream struct {
		b     []byte
		lines []int
	}
	streams := map[uint32]*stream{}
	for i, l := range lines {
		s := streams[l.file]
		switch l.what {
		case say:
			if s == nil {
				s = &stream{}
				streams[l.file] = s
			}
			s.b = append(s.b, l.p...)
			for range l.p {
				s.lines = append(s.lines, i)
			}
		case unsaid:
			s.b, s.lines = s.b[:len(s.b)-l.at], s.lines[:len(s.lines)-l.at]
		}
	}
	var all []told
	for port, s := range streams {
		who := w.sessions[port]
		if who == nil {
			continue // the harness asking whether kollo is ready
		}
		from := bytes.NewReader(s.b)
		r := bufio.NewReader(from)
		for _, learn := range who.learn {
			got, err := readReply(r)
			if err != nil {
				break // cut off here
			}
			if learn == nil {
				continue
			}
			end := len(s.b) - from.Len() - r.Buffered()
			f := facts{}
			learn(got, f)
			for key, n := range f {
				if n >= 0 {
					all = append(all, told{s.lines[end-1], key, n})
				}
			}
		}
	}
	return all
}

func writeFiles(t testing.TB, files map[string][]byte) string {
	dir := t.TempDir()
	for name, p := range files {
		if err := os.WriteFile(filepath.Join(dir, name), p, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	return dir
}

// inspect starts kollo on some files, without the fake disk, and checks that
// everything it ever promised is still true.
func inspect(t testing.TB, files map[string][]byte, promised, issued facts) error {
	k := newKollo(t, writeFiles(t, files))
	k.logSize = powerLogSize
	k.start()
	defer os.RemoveAll(k.dir)
	defer k.kill()
	if err := k.ready(); err != nil {
		return err
	}
	c, err := dial(k.addr)
	if err != nil {
		return err
	}
	defer c.Close()
	var ask strings.Builder
	var keys []string
	for key := range promised {
		keys = append(keys, key)
	}
	pairs := 0
	for key := range issued {
		if name, ok := strings.CutPrefix(key, "left:"); ok {
			keys = append(keys, "left:"+name, "right:"+name)
			pairs++
		}
	}
	for _, key := range keys {
		ask.WriteString(encode("GET", key))
	}
	go io.WriteString(c, ask.String())
	got := map[string]int64{}
	for _, key := range keys {
		r, err := readReply(c.r)
		if err != nil {
			return err
		}
		if r.bulk {
			got[key] = r.number()
		}
	}
	for key, n := range promised {
		if got[key] < n {
			return fmt.Errorf("%s: somebody was told %d, but it's %d after the power cut", key, n, got[key])
		}
	}
	for key, n := range got {
		name, left := strings.CutPrefix(key, "left:")
		if left && got["right:"+name] != n {
			return fmt.Errorf("half a transaction: left:%s is %d, right:%s is %d", name, n, name, got["right:"+name])
		}
		if most, ok := issued[key]; ok && n > most {
			return fmt.Errorf("%s is %d, and nobody ever asked for more than %d", key, n, most)
		}
	}
	return nil
}

// Small logs, so that switching logs and tidying happen all the time.
const powerLogSize = 16 << 10

// TestPowerCut is the promise of the project in one test: whatever kollo has
// told anyone, even in passing, is still true after a power cut one instant
// later.
//
// It lets visitors loose on a kollo that keeps being killed and restarted,
// with every write, flush and reply on record. Then it goes back over the
// record, cuts the power at many different points, and starts kollo on what
// the disk could have been left with. It does this for a few lives in a row,
// each one starting from the wreckage of the last.
func TestPowerCut(t *testing.T) {
	lives, cuts := 3, setting("CUTS", 450)
	w := &crowd{sessions: map[uint32]*session{}, issued: facts{}}
	files := map[string][]byte{}
	before := facts{} // promised in earlier lives
	var visit atomic.Int64
	var checked, promises atomic.Int64
	tidied := 0
	r := rand.New(rand.NewPCG(uint64(time.Now().UnixNano()), 0))

	for life := range lives {
		w.taken.Clear() // steps nobody was told about may have been undone
		k := newKollo(t, writeFiles(t, files))
		k.logSize = powerLogSize
		k.disk = newFakeDisk(t)
		os.WriteFile(filepath.Join(k.disk, "slow"), fmt.Appendf(nil, "%d", []int{1500, 0, 300}[life%3]), 0o644)
		k.startAndWait()
		var rec record

		var stop atomic.Bool
		var wg sync.WaitGroup
		for me := range 16 {
			wg.Go(func() {
				for !stop.Load() {
					s, err := w.dial(k.addr)
					for err == nil && !stop.Load() {
						err = visits[rand.IntN(len(visits))](w, s, me, visit.Add(1))
					}
					if s != nil {
						s.Close()
					}
				}
			})
		}
		for range 4 {
			time.Sleep(time.Duration(20+rand.IntN(120)) * time.Millisecond)
			k.kill()
			rec.collect(t, k)
			k.start()
		}
		time.Sleep(100 * time.Millisecond)
		k.kill()
		stop.Store(true)
		wg.Wait()
		rec.collect(t, k)
		lines := rec.lines
		said := w.whatWasTold(t, lines)
		promises.Add(int64(len(said)))
		all := newDisk(files)
		for _, l := range lines {
			all.apply(l)
			if l.what == renamed && bytes.HasPrefix(l.p, []byte("snap")) {
				tidied++
			}
		}
		if err := all.explains(k.dir); err != nil {
			t.Fatalf("the record is incomplete: %v", err)
		}

		// Cut the power. Half of the time close to where a file is created,
		// renamed or removed, because those moments are rare and delicate.
		var delicate []int
		for i, l := range lines {
			if l.what == open || l.what == renamed || l.what == removed || l.what == start {
				delicate = append(delicate, i)
			}
		}
		where := make([]int, cuts/lives)
		for i := range where {
			where[i] = r.IntN(len(lines) + 1)
			if i%2 == 0 {
				where[i] = min(len(lines), max(0, delicate[r.IntN(len(delicate))]-3+r.IntN(12)))
			}
		}
		slices.Sort(where)
		type job struct {
			files map[string][]byte
			facts facts
			at    int
		}
		jobs := make(chan job)
		var failed atomic.Pointer[string]
		var checkers sync.WaitGroup
		for range 4 {
			checkers.Go(func() {
				for j := range jobs {
					if failed.Load() != nil {
						continue
					}
					if err := inspect(t, j.files, j.facts, w.issued); err != nil {
						s := fmt.Sprintf("life %d, power cut at step %d of %d: %v", life+1, j.at, len(lines), err)
						failed.Store(&s)
					}
					checked.Add(1)
				}
			})
		}
		d := newDisk(files)
		done, next := 0, 0
		promised := maps.Clone(before)
		slices.SortFunc(said, func(a, b told) int { return a.line - b.line })
		var wreck job
		for _, at := range where {
			for ; done < at; done++ {
				d.apply(lines[done])
			}
			for ; next < len(said) && said[next].line < at; next++ {
				promised.add(said[next].key, said[next].n)
			}
			wreck = job{d.after(r, []float64{0, 0.5, 0.9, 1}[r.IntN(4)]), maps.Clone(promised), at}
			jobs <- wreck
		}
		close(jobs)
		checkers.Wait()
		if s := failed.Load(); s != nil {
			t.Fatal(*s)
		}
		files, before = wreck.files, wreck.facts
	}
	if n := w.clashes.Load(); n != 0 {
		t.Errorf("WATCH let two visitors take the same step %d times", n)
	}
	if tidied == 0 {
		t.Error("the logs were never tidied, so that wasn't tested")
	}
	t.Logf("%d power cuts, %d kills, %d visits, %d promises, logs tidied %d times",
		checked.Load(), lives*5, visit.Load(), promises.Load(), tidied)
}

// TestPowerCutWhileStarting covers a rare moment that decides whether tidying
// is safe. kollo is killed just after giving a file its real name, before that
// name is permanent. It starts again, sees the file, and relies on it. Then the
// power goes out. This tries every step of that second start.
func TestPowerCutWhileStarting(t *testing.T) {
	r := rand.New(rand.NewPCG(uint64(time.Now().UnixNano()), 3))
	cuts := 0
	for _, name := range []string{"snap-", "log-"} {
		k := newKollo(t, t.TempDir())
		k.logSize = powerLogSize
		k.disk = newFakeDisk(t)
		k.startAndWait()
		var rec record
		k.mayStop = true
		os.WriteFile(filepath.Join(k.disk, "kill"), []byte(name), 0o644)
		c := k.dial()
		var told int64
		for told < 100000 {
			got, err := c.do("INCRBY", "n", "1")
			if err != nil {
				break
			}
			told = got.number()
		}
		if told == 100000 {
			t.Fatal("it was never killed")
		}
		<-k.exited
		os.Remove(filepath.Join(k.disk, "kill"))
		rec.collect(t, k)
		before := len(rec.lines)
		k.startAndWait()
		k.kill()
		rec.collect(t, k)

		d := newDisk(nil)
		for i, l := range rec.lines {
			for range 20 {
				if i < before {
					break
				}
				if err := inspect(t, d.after(r, 0.5), facts{"n": told}, facts{}); err != nil {
					t.Fatalf("killed after renaming to %s, power cut at step %d of the next start: %v", name, i-before, err)
				}
				cuts++
			}
			d.apply(l)
		}
	}
	t.Logf("%d power cuts", cuts)
}
