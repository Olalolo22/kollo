// The journal makes writes survive. Three threads share the work:
//
//	the loop    runs commands and collects their records in an open frame
//	the scribe  puts one frame at a time on disk, and waits until it's there
//	the tidier  loads everything at the start, keeps the next log ready, and
//	            boils finished logs down into a snapshot
//
// The loop never waits for the other two. All the functions here belong to
// the loop.
#pragma once
#include "table.h"

// journal_start returns right away. The table fills up in the background and
// must be left alone until journal_loaded says so. When something finishes, a
// number is written to the eventfd wake; answer with journal_collect.
void journal_start(const char *folder, size_t log_size, struct table *t, int wake);
bool journal_loaded(void);
void journal_collect(void);

// journal_landed is a quick glance: is there a saved frame to collect? The
// bell says the same, but the loop only hears it once a round.
bool journal_landed(void);

// journal_room says whether this many bytes of records can be saved. Ask
// before changing anything: once a write is accepted, it has a place to go.
enum room {
	ROOM_YES,
	ROOM_SOON,  // not until the disk catches up
	ROOM_NONE,  // the disk is full
	ROOM_NEVER, // bigger than a frame may be
};
enum room journal_room(size_t bytes);

// journal_set adds a record to the open frame and returns the version to
// store with the key. Versions only go up.
u64 journal_set(const char *key, u32 klen, const char *val, u32 vlen);

// journal_push hands the open frame to the scribe, unless it's still busy
// with the last one or there is nothing to save. It returns true if a frame
// left. Until the next one can go, the open frame keeps growing, so the slower
// the disk, the more writes share each trip.
bool journal_push(void);

// journal_frame returns the frame that must be on disk before anyone may hear
// about this version, or 0 if it already is.
u64 journal_frame(u64 version);
u64 journal_saved(void); // the last frame known to be on disk

// journal_finish waits until every accepted write is on disk.
void journal_finish(void);
