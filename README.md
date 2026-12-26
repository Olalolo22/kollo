# kollo

A small Redis, written in C from scratch. When it says something is saved, it stays saved, even if the power goes out the next instant.

It knows eight commands, and exists to do one job: take the place of Redis under [shorrt](https://github.com/Olalolo22/shorrt), a URL shortener that never loses a click. shorrt's own crash test passes on it without a single change: 60 servers killed, the store killed 20 times, 1,689,053 redirects, **0 clicks lost, 0 counted twice.**

That test can't see a power cut, so we built one that can. We cut the power at 31,360 different moments and checked everything kollo had told anyone. **0 broken promises.**

**Why it's built this way: [DECISIONS.md](DECISIONS.md)**

## Try it

You need Linux (WSL should be fine), a C compiler and `make`. There is nothing else to install.

```sh
git clone https://github.com/Olalolo22/kollo && cd kollo
make
mkdir -p data && ./kollo --dir data
```

`redis-cli` works with it. In another terminal:

```sh
redis-cli set hello world
redis-cli get hello
```

Now kill it with `kill -9`, start it again, and ask once more.

To run shorrt on it, start shorrt as usual. It looks for its store on port 6379, and that's where kollo is.

## What happens when you save something

1. The loop runs your command and puts a note in the next batch: "this key is now 7".
2. A helper writes the batch to the log and waits until the disk has it.
3. Only then do you get your OK. Anyone who asks for that key in the meantime waits as well.
4. When a log is full, a second helper boils the old ones down to one clean file, without bothering the loop.

If kollo dies before step 3, nobody was told anything. If it dies after, the note is on disk, and it gets read back on the next start.

## Break it yourself

The tests need Go 1.25 or newer, and compare with a real Redis if you have one.

```sh
cd test
go test -v .                                  # everything, about a minute
CUTS=30000 go test -v -run PowerCut .         # many more power cuts, about two minutes
go test -v -run Safeguards .                  # take out each safeguard, and see the tests complain
```

To run shorrt's crash test on kollo, from the shorrt folder:

```sh
PATH=/path/to/kollo/test/stand-in:$PATH KILLS=60 go test ./test -run Kill -v
```

To repeat the races (about ten minutes, needs Redis): `test/race.sh`

## What it knows

`PING` `GET` `SET` (with `NX`) `INCRBY` `WATCH` `UNWATCH` `MULTI` `EXEC`

Keys and values can be up to 1 MB each. There are no passwords, no deleting and no expiry, so keep it on a private network and don't expect a full Redis.

## What's where

| File | What it does |
|---|---|
| `src/server.c` | The loop: talks to everyone |
| `src/commands.c` | The eight commands, and which answers have to wait |
| `src/table.c` | The table that holds everything |
| `src/journal.c` | Saving, loading and tidying |
| `src/file.c` | What the files look like |
| `src/resp.c` | The Redis language |
| `test/power_test.go` | The power cuts |
| `test/safeguards_test.go` | Checks that the tests can fail |
| `test/c/fakedisk.c` | The disk that can lose power |

This is the second project in a series. The first is [shorrt](https://github.com/Olalolo22/shorrt).
