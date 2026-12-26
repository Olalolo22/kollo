package test

import (
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strings"
	"testing"
)

// safeguards lists what keeps data safe, and for each one, how to take it out,
// which test should notice, and what it should say. The last one matters: a
// test that fails for some other reason hasn't noticed anything.
var safeguards = []struct{ name, file, find, replace, test, says string }{
	{"wait for the disk before saying OK", "journal.c",
		"if (version <= saved_version)\n\t\treturn 0;", "return 0;", "TestPowerCut", `somebody was told`},
	{"hold back reads that show unsaved data", "commands.c",
		"if (e && e->version > seen)\n\t\tseen = e->version;", "", "TestPowerCut", `somebody was told`},
	{"flush, not just write", "journal.c",
		"if (!err && fdatasync(to.fd))", "if (0)", "TestPowerCut", `is damaged or missing|somebody was told`},
	{"a checksum on every frame", "file.c",
		"f->sum == frame_sum(f, r->b.p + r->pos + FRAME_SIZE)", "true", "TestPowerCut", `makes no sense|somebody was told|half a transaction|nobody ever asked`},
	{"a whole transaction in one frame", "commands.c",
		"lookup(&words[0])->run(c, words, count);", "lookup(&words[0])->run(c, words, count), journal_push();", "TestPowerCut", `half a transaction`},
	{"make a new log's name permanent", "journal.c",
		"err = flush_folder();\n\tif (err) {\n\t\tclose(fd);", "err = 0;\n\tif (err) {\n\t\tclose(fd);", "TestPowerCut", `somebody was told|is damaged or missing`},
	{"flush a snapshot before using it", "journal.c",
		"if (!d.err && fsync(d.fd))", "if (0)", "TestPowerCut", `snap-.*damaged`},
	{"make a snapshot's name permanent before deleting the logs", "journal.c",
		"d.err = flush_folder();", "d.err = 0;", "TestPowerCut", `is damaged or missing|somebody was told`},
	{"at the start, save the last log again", "journal.c",
		"save_again(name, end);", "(void)end;", "TestPowerCut", `is damaged or missing|somebody was told`},
	{"at the start, settle which files exist", "journal.c",
		"int err = flush_folder();", "int err = 0;", "TestPowerCutWhileStarting", `is damaged or missing|somebody was told`},
	{"stop when a flush fails", "journal.c",
		`die("the disk did not take a write, stopping: %s", strerror(err));`, "{}", "TestDyingDisk", `the flush failed and kollo said`},
	{"make sure there is room before accepting a write", "journal.c",
		"shared.ready ? ROOM_YES : shared.trouble ? ROOM_NONE : ROOM_SOON", "ROOM_YES", "TestFullDisk", `after [0-9]+ writes`},
	{"refuse to start if an old write is damaged", "journal.c",
		"if (frame_later(&r, frame + 1))", "if (0)", "TestDamagedFiles", `kollo didn't mind`},
	{"check the logs before throwing them away", "journal.c",
		"if (frame != last_frame) {", "if (0) {", "TestTidyingNoticesDamage", `it never noticed`},
	{"say loading until everything is back", "commands.c",
		"if (!journal_loaded() && cmd->run != multi", "if (!journal_loaded() && cmd->run != get && cmd->run != multi", "TestNeverForgetsWhileLoading", `while loading, kollo said \$-1`},
	{"refuse a transaction that loading ends half way through", "commands.c",
		"&& cmd->run != multi && cmd->run != exec) {", ") {", "TestNeverForgetsWhileLoading", `half a transaction got in while loading`},
	{"WATCH", "commands.c",
		"changed |= (e ? e->version : 0) != c->watch[i].version;", "(void)e;", "TestSameAsRedis", `Redis answered \*-1`},
	{"one kollo per folder", "journal.c",
		"if (flock(dir, LOCK_EX | LOCK_NB))", "if (0)", "TestOneKolloPerFolder", `two kollos in the same folder`},
}

// TestSafeguards checks the tests themselves. It takes the safeguards out one
// at a time and expects the right test to fail. If one still passes, either
// the safeguard isn't needed or the test isn't looking.
func TestSafeguards(t *testing.T) {
	if os.Getenv("KOLLO") != "" {
		t.Skip("already testing another build")
	}
	if testing.Short() {
		t.Skip("builds kollo many times")
	}
	for _, s := range safeguards {
		t.Run(s.name, func(t *testing.T) {
			dir := t.TempDir()
			if err := os.CopyFS(dir, os.DirFS("../src")); err != nil {
				t.Fatal(err)
			}
			path := filepath.Join(dir, s.file)
			code, err := os.ReadFile(path)
			if err != nil {
				t.Fatal(err)
			}
			if n := strings.Count(string(code), s.find); n != 1 {
				t.Fatalf("found %d places to break in %s, want 1. Has the code changed?", n, s.file)
			}
			os.WriteFile(path, []byte(strings.Replace(string(code), s.find, s.replace, 1)), 0o644)
			broken := filepath.Join(dir, "kollo")
			sources, _ := filepath.Glob(filepath.Join(dir, "*.c"))
			args := append([]string{"-std=c11", "-D_GNU_SOURCE", "-O2", "-w", "-pthread", "-o", broken}, sources...)
			if out, err := exec.Command("cc", args...).CombinedOutput(); err != nil {
				t.Fatalf("%v\n%s", err, out)
			}

			says := regexp.MustCompile(s.says)
			// Some of these need bad luck to show, so give luck a few chances.
			for try := 1; try <= 5; try++ {
				c := exec.Command(os.Args[0], "-test.run", "^"+s.test+"$", "-test.v")
				c.Env = append(os.Environ(), "KOLLO="+broken, "CUTS=1500")
				b, err := c.CombinedOutput()
				if err == nil {
					continue
				}
				for _, l := range strings.Split(string(b), "\n") {
					if says.MatchString(l) {
						t.Logf("%s noticed (try %d): %s", s.test, try, strings.TrimSpace(l))
						return
					}
				}
				t.Fatalf("%s failed, but not for the reason it should:\n%s", s.test, b)
			}
			t.Errorf("%s passes without it", s.test)
		})
	}
}
