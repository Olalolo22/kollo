package test

// What a disk remembers. This reads the list that c/fakedisk.c writes and
// works out what could be left after a power cut at any point in it.

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"maps"
	"math/rand/v2"
	"os"
	"path/filepath"
	"slices"
	"testing"
)

const sector = 512 // the most a disk promises to write in one piece

type write struct {
	at   int
	p    []byte
	lost bool // its flush failed, so no later flush will save it either
}

// file is what is surely on the disk, plus writes that may or may not be.
type file struct {
	saved   []byte
	waiting []write
}

// change is a new name, a moved one (from is set) or a removed one (no file).
type change struct {
	name, from string
	file       *file
}

type disk struct {
	names    map[string]*file
	waiting  []change
	open     map[uint32]*file
	flushing map[uint32]int // how many waiting writes each running flush covers
}

func newDisk(files map[string][]byte) *disk {
	d := &disk{names: map[string]*file{}}
	for name, p := range files {
		d.names[name] = &file{saved: p}
	}
	d.restart()
	return d
}

// restart forgets the open files, but not what is still waiting: when only
// the program dies, the system keeps everything.
func (d *disk) restart() {
	d.open, d.flushing = map[uint32]*file{}, map[uint32]int{}
}

func put(b []byte, at int, p []byte) []byte {
	if n := at + len(p) - len(b); n > 0 {
		b = append(b, make([]byte, n)...)
	}
	copy(b[at:], p)
	return b
}

func (c change) apply(names map[string]*file) {
	if c.from != "" && names[c.from] == c.file {
		delete(names, c.from)
	}
	if c.file == nil {
		delete(names, c.name)
	} else {
		names[c.name] = c.file
	}
}

// visible is what the names in the folder mean as long as the power is on.
func (d *disk) visible() map[string]*file {
	names := maps.Clone(d.names)
	for _, c := range d.waiting {
		c.apply(names)
	}
	return names
}

// The kinds of line in a trace. fakedisk.c has the same list.
const (
	start = iota + 1
	open
	wrote
	flushing
	flushed
	unflushed
	renamed
	removed
	say
	unsaid
	nothing // it was about to, but it didn't
)

type line struct {
	what, file uint32
	at         int
	p          []byte
}

func (d *disk) apply(l line) {
	switch l.what {
	case start:
		d.restart()
	case open:
		f := &file{}
		d.open[l.file] = f
		d.waiting = append(d.waiting, change{name: string(l.p), file: f})
	case wrote:
		f := d.open[l.file]
		f.waiting = append(f.waiting, write{at: l.at, p: l.p})
	case renamed:
		from, to, _ := bytes.Cut(l.p, []byte{0})
		d.waiting = append(d.waiting, change{name: string(to), from: string(from), file: d.visible()[string(from)]})
	case removed:
		d.waiting = append(d.waiting, change{name: string(l.p)})
	case flushing:
		if l.file == 0 {
			d.flushing[0] = len(d.waiting)
		} else {
			d.flushing[l.file] = len(d.open[l.file].waiting)
		}
	case flushed, unflushed:
		n := d.flushing[l.file]
		if l.file == 0 {
			if l.what == flushed {
				for _, c := range d.waiting[:n] {
					c.apply(d.names)
				}
				d.waiting = slices.Clone(d.waiting[n:])
			}
			return
		}
		f := d.open[l.file]
		var left []write
		for i, w := range f.waiting {
			switch {
			case i >= n || w.lost:
				left = append(left, w)
			case l.what == unflushed:
				w.lost = true
				left = append(left, w)
			default:
				f.saved = put(f.saved, w.at, w.p)
			}
		}
		f.waiting = left
	}
}

// after returns the files as they are once the power is back. Whatever wasn't
// flushed made it with probability p, name by name and sector by sector.
func (d *disk) after(r *rand.Rand, p float64) map[string][]byte {
	names := maps.Clone(d.names)
	for _, c := range d.waiting {
		if r.Float64() < p {
			c.apply(names)
		}
	}
	files := map[string][]byte{}
	for name, f := range names {
		b := slices.Clone(f.saved)
		stale := map[int]bool{} // a sector that missed one write can't have a later one
		for _, w := range f.waiting {
			for at := w.at; at < w.at+len(w.p); {
				s := at / sector
				end := min((s+1)*sector, w.at+len(w.p))
				if !stale[s] && r.Float64() < p {
					b = put(b, at, w.p[at-w.at:end-w.at])
				} else {
					stale[s] = true
				}
				at = end
			}
		}
		files[name] = b
	}
	return files
}

// record is everything one kollo did, over all its runs.
type record struct{ lines []line }

// collect takes in the list of the run that was just killed. Call it before
// starting the next one.
func (r *record) collect(t testing.TB, k *kollo) {
	t.Helper()
	path := filepath.Join(k.disk, "trace")
	b, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.Truncate(path, 0); err != nil {
		t.Fatal(err)
	}
	last := map[uint32]int{} // the last line of each thread
	for len(b) >= 32 {
		n := int(binary.LittleEndian.Uint64(b[24:]))
		if len(b) < 32+n {
			break // cut short by kill -9, so what it says never happened
		}
		last[binary.LittleEndian.Uint32(b[8:])] = len(r.lines)
		r.lines = append(r.lines, line{
			what: binary.LittleEndian.Uint32(b),
			file: binary.LittleEndian.Uint32(b[4:]),
			at:   int(binary.LittleEndian.Uint64(b[16:])),
			p:    b[32 : 32+n],
		})
		b = b[32+n:]
	}
	// Did those last lines really happen? The folder knows.
	for _, i := range last {
		l := &r.lines[i]
		exists := func(name []byte) bool {
			_, err := os.Stat(filepath.Join(k.dir, string(name)))
			return err == nil
		}
		switch l.what {
		case renamed:
			from, _, _ := bytes.Cut(l.p, []byte{0})
			if exists(from) {
				l.what = nothing
			}
		case removed:
			if exists(l.p) {
				l.what = nothing
			}
		case wrote:
			d := newDisk(nil)
			for _, before := range r.lines[:i] {
				d.apply(before)
			}
			// Even one write can be stopped half way.
			for name, f := range d.visible() {
				if f == d.open[l.file] {
					real, _ := os.ReadFile(filepath.Join(k.dir, name))
					real = real[min(l.at, len(real)):]
					n := 0
					for n < min(len(real), len(l.p)) && real[n] == l.p[n] {
						n++
					}
					l.p = l.p[:n]
				}
			}
		}
	}
}

func newFakeDisk(t testing.TB) string {
	dir := t.TempDir()
	if err := os.WriteFile(filepath.Join(dir, "trace"), nil, 0o644); err != nil {
		t.Fatal(err)
	}
	return dir
}

// explains checks that the model knows about every byte in a real folder. If
// it doesn't, the record isn't worth much. Unfinished files don't count:
// kollo itself never looks at those.
func (d *disk) explains(dir string) error {
	want := d.after(rand.New(rand.NewPCG(1, 1)), 1)
	maps.DeleteFunc(want, func(name string, _ []byte) bool { return filepath.Ext(name) == ".tmp" })
	real, err := os.ReadDir(dir)
	if err != nil {
		return err
	}
	for _, f := range real {
		if filepath.Ext(f.Name()) == ".tmp" {
			continue
		}
		got, err := os.ReadFile(filepath.Join(dir, f.Name()))
		if err != nil {
			return err
		}
		if p, ok := want[f.Name()]; !ok || !bytes.Equal(got, p) {
			return fmt.Errorf("%s has %d bytes, but %d on record", f.Name(), len(got), len(p))
		}
		delete(want, f.Name())
	}
	for name := range want {
		return fmt.Errorf("%s is on record, but it isn't there", name)
	}
	return nil
}
