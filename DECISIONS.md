# Why it's built this way

What we had to decide, what we picked, what it costs us, and what we saw when we tested it.

The job: **replace Redis under [shorrt](https://github.com/Olalolo22/shorrt), and never go back on anything once we've said it's saved.**

| | We picked | We gave up |
|---|---|---|
| [1. What a power cut can take](#1-what-a-power-cut-can-take) | Nothing | Fast writes on a slow disk |
| [2. One loop, or threads](#2-one-loop-or-threads) | One loop, plus a helper that waits for the disk | The simplest code |
| [3. Growing the table](#3-growing-the-table) | One slot for each new key | Slightly faster lookups |
| [4. Tidying the log](#4-tidying-the-log) | A second helper that only reads old files | Some disk time and part of a processor core |

---

## 1. What a power cut can take

**The question:** when kollo says "saved", what can still go wrong?

When a program writes to a file, the system keeps the bytes in memory for a while. That survives the program being killed. It doesn't survive the power going out. For that you have to wait until the disk says it's done.

| Option | A power cut takes | Cost |
|---|---|---|
| Flush once a second | About a second of writes | Almost nothing |
| **Flush before every answer** | Nothing | Every write waits for the disk |

**We picked nothing.** shorrt deletes its own copy of the clicks as soon as we say OK, so our OK has to be worth something.

**It brought three things along:**

- **Reads sometimes wait too.** Say a shorrt server dies halfway through a batch, comes back, and asks "what's the last batch you have?". If we answer with a number that isn't on disk yet, shorrt deletes its file. Then the power goes, and those clicks are gone from both places. So kollo holds back *any* answer that shows unsaved data, until it's saved. All other answers leave right away.
- **`kill -9` can't test this.** The system keeps the bytes when only the program dies. We checked: a kollo that never waits for the disk passes shorrt's crash test, 691,273 clicks and not one lost. So we built a fake disk that can lose power (see [below](#the-power-cut-test)).
- **Our disk was flattering us.** shorrt's notes say a flush takes 0.107 ms. That cloud machine turns out to run with a disk setting (`nobarrier`) that skips the slowest part of a flush. One popular consumer drive takes [about 3 ms](https://smalldatum.blogspot.com/2026/01/ssds-power-loss-protection-and-fsync.html). So we also measured everything on a disk slowed down to 3 ms.

## 2. One loop, or threads

**The question:** how do we serve everyone while we wait for the disk?

We raced three rough versions first: 64 clients reading, 8 writing nonstop, a 3 ms disk.

| Option | Reads a second | Typical read | The catch |
|---|---|---|---|
| One loop does everything | 12,000 | 4.2 ms | Every read waits behind every flush |
| **One loop, plus a disk helper** | 168,000 | 0.26 ms | Has to track which answers must wait |
| A thread for each client | 123,000 | 0.27 ms | Locks around everything |

**We picked the loop with a helper.** The loop runs every command, one at a time, so commands never get in each other's way and `WATCH` stays simple. The helper does one thing: take what has piled up, write it, wait for the disk, say so.

While the disk is busy, new writes pile up and share the next trip. The slower the disk, the more of them share.

At shorrt's real pace, about three writes a second, all three versions feel the same. This choice is for busier days and slower disks.

## 3. Growing the table

**The question:** the table that holds the keys has to get bigger as keys arrive. How, without everyone waiting?

| Option | Longest pause at 1 million keys | At 16 million | The catch |
|---|---|---|---|
| Move everything at once | 52 ms | 898 ms | shorrt gives up after 500 ms |
| Two tables, moving a bit at a time (Redis) | 0.3 ms | 3.4 ms | Two tables at once, and lookups may check both |
| **One slot for each new key** | 0.2 ms | 0.7 ms | Some slots are a little fuller than others |

**We picked one slot at a time** (it's called linear hashing). Each new key splits one slot into two, in order. There is never a big move, because the move is spread over every key that ever arrives.

A normal array would still have to be copied when it runs out of room. So we ask Linux for room for four billion slots up front. It only hands over real memory for the parts we use.

**What we saw** in the finished kollo: the worst pause was 0.6 ms at 1 million keys and 1.1 ms at 16 million. The price is lookups. In the rough versions, at 16 million keys, they took 125 ns against 87 ns for Redis's way. Next to a 0.3 ms trip over the network, nobody will notice.

## 4. Tidying the log

**The question:** every write goes at the end of a log. By our sums, 100 busy links make about 750 MB of it a day, for 100 numbers. Who cleans up, and who waits while they do?

| Option | The catch |
|---|---|
| Only when kollo starts | The disk fills up until then |
| Copy the whole program and let the copy write everything out (Redis) | Froze for 16 ms at 10 million keys, and writes to memory took up to 12 times as long while the copy lived |
| Walk through the live table in small steps | Takes a little time from the loop, all the time |
| **Work from the old log files alone** | Reads things back from disk that are already in memory |

**We picked the last one.** It wasn't on the first list. It came from the question "is there an option with the least lookup time *and* the least write time?".

The answer: a lookup never touches the log, and a write always costs one wait for the disk, so tidying can't make either faster. All it can do is stay out of the way. The way to do that is to never touch the live table. A second helper takes logs that are finished, keeps the last value of each key, writes one clean file (a snapshot), and only then deletes the logs. The loop does nothing extra.

Two things make it safe:

- **The log says "this key is now 7", never "add 3".** So reading something twice does no harm.
- **It checks before it deletes.** If a log turns out to be damaged, kollo keeps every file and says so. A clean snapshot made from a damaged log would bury the loss for good.

**Does it stay out of the way?** Mostly. 32 clients reading, 32 writing nonstop:

| | Typical read | Slowest 1% of reads | Typical write | Slowest 1% of writes |
|---|---|---|---|---|
| Tidying off | 0.28 ms | over 0.56 ms | 0.61 ms | over 1.6 ms |
| Tidying as it comes | 0.26 ms | over 0.70 ms | 0.65 ms | over 3.4 ms |
| Tidying nonstop (worst case) | 0.23 ms | over 1.15 ms | 0.67 ms | over 3.7 ms |

The loop doesn't notice, but the disk does: while a tidy-up runs, the slowest writes take about twice as long. It's also a lot busier here than shorrt will ever make it.

---

## The power-cut test

A fake disk sits between kollo and the real one. It writes down every write, every flush, every rename, and **everything kollo says to anyone**, in order.

Then we go back over that list, stop at any point, and ask what a real disk could be left with. Whatever was flushed is there. Whatever wasn't may be there, or not, or half: we decide by dice, 512 bytes at a time. We start kollo on the result and check one rule:

> Whatever kollo had told anyone by then, even in passing, is still true.

| | |
|---|---|
| Power cuts | 31,360 |
| Answers that promised something | 23,264 |
| Broken promises | **0** |
| Half-applied transactions | **0** |

## shorrt's own crash test

Same test, same code, not a line of shorrt changed. A small stand-in called `redis-server` starts kollo instead.

| | |
|---|---|
| Server kills | 60 |
| Store kills | 20 |
| Redirects received | 1,689,053 |
| Lost | **0** |
| Counted twice | **0** |

(1,689,054 were counted. The extra one belongs to a visitor whose server was killed before it could answer.)

## Then we checked that the tests can fail

We took out the safeguards one at a time. Each time the right test has to fail, *and for the right reason*. This runs with the other tests, so a new test that stops looking gets caught as well.

| We removed | What went wrong |
|---|---|
| Waiting for the disk | Somebody was told 202, and it was 116 after the power cut |
| Holding back reads | Somebody was told 5, and it was 4 |
| The flush itself | Saved writes missing from the middle of the log |
| The checksum | Half-written data was read as real |
| Keeping a transaction in one piece | One half said 58, the other 33 |
| Making a new log's name permanent | The whole log was gone after a power cut |
| Flushing a snapshot before using it | The snapshot was damaged |
| Making a snapshot's name permanent before deleting the logs | No snapshot, and no logs either |
| Saving the last log again at the start | Data that was only in memory got lost |
| Settling which files exist at the start | Logs were deleted for a snapshot that then vanished |
| Stopping when a flush fails | "OK" for a write that never reached the disk |
| Checking for room first | It crashed on a full disk |
| Refusing to start on damaged data | It started with old values and said nothing |
| Checking the logs before deleting them | A damaged log was tidied away |
| Saying "loading" | "No such key" for a key that exists |
| Refusing a transaction that loading cuts in half | One half in, the other half not |
| `WATCH` | kollo went ahead where Redis stopped |
| One kollo per folder | Two kollos in the same files |

**What this taught us about our own tests.** The first time, one of these "failed" only because a port was in use, which proves nothing. That's why each one now has to fail with the right words. And one safeguard could be removed without any test noticing. It mattered, but only if kollo is killed in the instant after a rename and the power goes during the next start. That moment now has a test of its own.

## What the tests caught in kollo

- **A crash under a very long queue of writes.** The loop could send off a new batch before noticing that the last one had landed. An assertion caught it.
- **Half a transaction while starting up.** If loading finished in the middle of a client's `MULTI ... EXEC`, only the second half ran. Now all of it is refused, as Redis does.
- **Two threads touching the same number.** Harmless by luck. A checker that watches for this found it.

## Making writes faster

"The least write time" also sent us looking for where the time goes. Two things turned up:

- **Writers kept missing the bus.** After a trip to the disk, clients get their answer and send their next write right away, just after the next trip has left. So each write sat through two trips. Now the next trip waits until as many clients are on board as last time, or for an eighth of a trip at most. On the 3 ms disk, with 64 writers, a typical write went from 7.8 to 4.2 ms.
- **The loop noticed too late.** The disk was done in 0.12 ms, but the loop only looked after serving everyone in line. Now it takes a quick look after each client. With 56 readers and 8 writers, a typical write went from about 1.2 to 0.66 ms. (Our first guess was a shortage of processor time. We tested that, and it was wrong.)

Next to a Redis that makes the same promise, with 56 readers and 8 writers:

| | kollo | Redis, flushing every time |
|---|---|---|
| Our disk: reads | 155,000/s, typically 0.32 ms | 87,000/s, typically 0.55 ms |
| Our disk: writes | 10,400/s, typically 0.66 ms | 12,400/s, typically 0.56 ms |
| 3 ms disk: reads | 155,000/s, typically 0.32 ms | 9,700/s, typically 5.3 ms |
| 3 ms disk: writes | 1,900/s, typically 4.0 ms | 1,400/s, typically 5.3 ms |

On a fast disk, Redis is still a bit quicker at writing. This isn't a claim that kollo beats Redis. It does eight things, and Redis does hundreds.

shorrt itself is as fast on kollo as it was on Redis: about 32,700 redirects a second against 32,200, on the same day. That's with kollo flushing every write, and Redis only once a second.

## Smaller calls

- **If a flush fails, kollo stops.** Trying again isn't safe: after a failed flush, Linux can [drop the data and still report success](https://wiki.postgresql.org/wiki/Fsync_Errors) the next time.
- **If the disk is full, kollo keeps going.** Reads work, writes are refused and change nothing. It checks for room *before* it changes anything, and carries on by itself when there is room again.
- **Damaged files mean no start.** If a broken part of the log has good parts after it, it was saved once and damaged later. kollo says so and refuses to start, because starting would quietly lose it.
- **Logs are made ahead of time, full of zeros.** Writing over existing space takes less work than making a file longer. In a rough version, saving 3 KB took 0.05 ms instead of 0.12.
- **No made-up options.** `SET key value EX 60` is an error, not a yes that forgets the 60.
- **Strangers can't pick keys that slow us down.** The table scrambles keys with a secret that's new on every start.

## What shorrt asked for

| shorrt's list | |
|---|---|
| The eight commands, spelled like Redis does | A million random commands to both, every answer the same |
| `MULTI`/`EXEC` is all or nothing, even in a crash | A transaction is one piece on disk, with one checksum |
| `WATCH` works | Checked against Redis, and by clients competing over the same key |
| Say "loading" until the data is back | 30 starts, told 126,995 times to wait, never told a lie |
| Only say OK once it would survive a crash | The power-cut test |

## What we haven't covered

- **A real plug, pulled.** The fake disk is stricter than most real ones, but it's still a model. And a disk that lies about flushing beats any program, as does a system told to skip part of it, like the machine we tested on.
- **Damage to the very last write.** From the outside it looks just like an unfinished one, so kollo drops it. It happened every time we flipped a bit there.
- **Very big transactions.** Everyone waits while one runs, about 1 ms for every 1,000 commands in it. A shorrt batch would need clicks on hundreds of thousands of different links to be a problem.
- **Deleting.** None of the eight commands delete, so the store only grows. A short link takes about 150 bytes of memory.
- **Starting takes time.** 5 million keys took 3.6 seconds after a `kill -9`. Until then the answer is "loading".
- **Passwords.** There are none. Keep it on a private network.
- **A second copy.** It's still the one thing that takes everything down with it.

## How we measured

One cloud machine with 2 cores, Linux, gcc 13 and Redis 7.0.15. Everything shared it, clients included, so read the speeds as a comparison and not as a record. The tables in decisions 2 and 3, and the options we didn't pick in 4, come from rough versions we built only to compare. Everything else is the real thing, and the commands are in the [README](README.md).
