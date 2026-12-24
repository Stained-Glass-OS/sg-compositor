#ifndef SG_RECOVER_H
#define SG_RECOVER_H

/* sg-compositor: when a display driver stops completing frames (ledger i1712).
 *
 * 2026-12-22, NVIDIA's driver: after a "Flip event timeout" every commit on
 * the output failed with EINVAL and the picture stayed as it was, until a
 * switch to another virtual terminal and back set the mode again. Windows
 * notices by itself (TDR), resets the display and carries on: the screen
 * flickers, programs keep running. This is the deciding part, one per output:
 * no wlroots in it and the time is passed in, so test/recover-test.c can run
 * every case; output.c feeds it and does what it says.
 *
 * Two things mean the display is stuck:
 *  - a frame given to the driver is not on the screen after SG_RECOVER_FLIP_MS
 *    (Windows' TdrDelay, 2 s), and still not after one more look at the
 *    driver's events;
 *  - frames have been refused for SG_RECOVER_FAIL_MS, at least
 *    SG_RECOVER_FAILS of them, with none taken in between.
 * Nothing is timed while no frame is under way, so an idle screen never
 * counts, and neither does time the machine slept or this program did not run
 * (stopped, starved): the wait then begins again. */

#include <stdbool.h>
#include <stdint.h>

#define SG_RECOVER_FLIP_MS 2000
#define SG_RECOVER_CONFIRM_MS 250
#define SG_RECOVER_FAIL_MS 1000
#define SG_RECOVER_FAILS 3
#define SG_RECOVER_RETRY_FRAME_MS 100 /* a refused frame is tried again */
#define SG_RECOVER_LATE_MS 500 /* the timer this late: we were not running */
#define SG_RECOVER_BACKOFF_MAX_MS 60000
#define SG_RECOVER_STABLE_MS 15000 /* good this long: the next fault is a new one */

struct sg_recover {
	int64_t flip_since; /* a frame is under way since; -1: none */
	bool confirming;
	int64_t fail_since; /* the first of the refused frames; -1: none */
	int fails;
	bool resetting; /* found stuck, no frame on the screen since */
	int attempts; /* resets for this fault */
	int64_t next_reset;
	int64_t good_since; /* the frame that ended the last fault; -1 */
	int64_t due; /* when the timer was asked for; -1: not */
	int64_t slept; /* boottime less monotonic, when the wait began */
};

enum sg_recover_action {
	SG_RECOVER_NONE,
	SG_RECOVER_FRAME, /* have a frame drawn: the last was refused */
	SG_RECOVER_RESET, /* set the output's mode again in full, then sg_recover_tried() */
};

void sg_recover_init(struct sg_recover *r);
/* the driver took a frame: its completion is awaited */
void sg_recover_committed(struct sg_recover *r, int64_t now);
/* the driver refused a frame */
void sg_recover_refused(struct sg_recover *r, int64_t now);
/* a frame is on the screen; the number of resets it took when that ends a fault, else 0 */
int sg_recover_completed(struct sg_recover *r, int64_t now);
/* no frames are expected (session switched away, output off or gone): waits
 * end, a fault under way is kept for when they are again */
void sg_recover_pause(struct sg_recover *r);
/* the output was turned off or on by someone else: the fault is over too */
void sg_recover_cancel(struct sg_recover *r);
/* the output is known to be off or stuck after a reset made elsewhere */
void sg_recover_lost(struct sg_recover *r, int64_t now);
/* the reset asked for was made; taken: the driver took the new mode */
void sg_recover_tried(struct sg_recover *r, int64_t now, bool taken);
/* what to do now; *wait: when to ask again, in ms, 0: not needed.
 * now is CLOCK_MONOTONIC, boot CLOCK_BOOTTIME, both in ms */
enum sg_recover_action sg_recover_poll(struct sg_recover *r, int64_t now, int64_t boot, int64_t *wait);
/* the same without acting: when to ask */
int64_t sg_recover_wait(struct sg_recover *r, int64_t now, int64_t boot);

#endif
