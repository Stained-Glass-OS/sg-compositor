/* sg-compositor: when a display driver stops completing frames: deciding that
 * it has, and when to reset the display (recover.h). */

#include "recover.h"

void
sg_recover_init(struct sg_recover *r)
{
	*r = (struct sg_recover){.flip_since = -1, .fail_since = -1, .good_since = -1, .due = -1};
}

static void
waits_end(struct sg_recover *r)
{
	r->flip_since = -1;
	r->confirming = false;
	r->fail_since = -1;
	r->fails = 0;
}

/* 0 for a new fault; then 1 s, 2 s, 4 s ... SG_RECOVER_BACKOFF_MAX_MS */
static int64_t
backoff(int attempts)
{
	int64_t ms = 1000;

	if (attempts <= 0) {
		return 0;
	}
#ifndef SG_MUTANT_RECOVER_NO_BACKOFF
	while (--attempts > 0 && ms < SG_RECOVER_BACKOFF_MAX_MS) {
		ms *= 2;
	}
#endif
	return ms < SG_RECOVER_BACKOFF_MAX_MS ? ms : SG_RECOVER_BACKOFF_MAX_MS;
}

static void
stuck(struct sg_recover *r, int64_t now)
{
	waits_end(r);
	r->resetting = true;
	if (r->good_since >= 0 && now - r->good_since >= SG_RECOVER_STABLE_MS) {
		r->attempts = 0;
	}
	r->good_since = -1;
	r->next_reset = now + backoff(r->attempts);
}

void
sg_recover_committed(struct sg_recover *r, int64_t now)
{
	r->fail_since = -1;
	r->fails = 0;
	/* from the first frame not completed: later ones do not put it off */
	if (r->flip_since < 0) {
		r->flip_since = now;
		r->confirming = false;
	}
}

void
sg_recover_refused(struct sg_recover *r, int64_t now)
{
	if (r->resetting && r->flip_since < 0) {
		return; /* known, and the next reset is set */
	}
	if (r->fails++ == 0) {
		r->fail_since = now;
	}
}

int
sg_recover_completed(struct sg_recover *r, int64_t now)
{
	int attempts = 0;

	if (r->flip_since < 0) {
		return 0; /* a frame wanted, not one completed */
	}
	r->flip_since = -1;
	r->confirming = false;
	if (r->resetting) {
		attempts = r->attempts;
		r->resetting = false;
		r->good_since = now;
	}
	return attempts;
}

void
sg_recover_pause(struct sg_recover *r)
{
	waits_end(r);
	r->due = -1;
}

void
sg_recover_cancel(struct sg_recover *r)
{
	waits_end(r);
	r->resetting = false;
	r->due = -1;
}

void
sg_recover_lost(struct sg_recover *r, int64_t now)
{
	stuck(r, now);
	if (r->attempts == 0) {
		r->attempts = 1;
		r->next_reset = now + backoff(1);
	}
}

void
sg_recover_tried(struct sg_recover *r, int64_t now, bool taken)
{
	waits_end(r);
	r->attempts++;
	r->next_reset = now + backoff(r->attempts);
	if (taken) {
		r->flip_since = now;
	}
}

/* The machine slept, or this program did not run: the driver's events may not
 * have been read yet, and the time says nothing about it. Waits begin again. */
static bool
was_away(struct sg_recover *r, int64_t now, int64_t boot)
{
	if (r->due < 0 || (now - r->due <= SG_RECOVER_LATE_MS && boot - now - r->slept <= SG_RECOVER_LATE_MS)) {
		return false;
	}
#ifdef SG_MUTANT_RECOVER_COUNT_SLEEP
	return false;
#endif
	if (r->flip_since >= 0) {
		r->flip_since = now;
		r->confirming = false;
	}
	if (r->fails) {
		r->fail_since = now;
		r->fails = 1;
	}
	r->due = -1;
	return true;
}

int64_t
sg_recover_wait(struct sg_recover *r, int64_t now, int64_t boot)
{
	int64_t at = -1;

	was_away(r, now, boot);
	if (r->due < 0) {
		r->slept = boot - now; /* a wait begins */
	}
	if (r->flip_since >= 0) {
		at = r->flip_since + SG_RECOVER_FLIP_MS + (r->confirming ? SG_RECOVER_CONFIRM_MS : 0);
	} else if (r->resetting) {
		at = r->next_reset;
	} else if (r->fails) {
		/* refused frames, however many, do not put the look off */
		at = now + SG_RECOVER_RETRY_FRAME_MS;
		if (r->due > now && r->due < at) {
			at = r->due;
		}
	}
	r->due = at < 0 ? -1 : at > now ? at : now + 1;
	return at < 0 ? 0 : r->due - now;
}

enum sg_recover_action
sg_recover_poll(struct sg_recover *r, int64_t now, int64_t boot, int64_t *wait)
{
	enum sg_recover_action action = SG_RECOVER_NONE;

	if (was_away(r, now, boot)) {
		/* nothing to judge yet */
	} else if (r->flip_since >= 0) {
		if (now - r->flip_since >= SG_RECOVER_FLIP_MS + SG_RECOVER_CONFIRM_MS && r->confirming) {
			if (r->resetting) {
				/* the reset was taken but shows nothing: on to the next */
				waits_end(r);
			} else {
				stuck(r, now);
			}
		} else if (now - r->flip_since >= SG_RECOVER_FLIP_MS) {
			/* its completion may be waiting to be read: look once more */
			r->confirming = true;
		}
	} else if (r->fails >= SG_RECOVER_FAILS && now - r->fail_since >= SG_RECOVER_FAIL_MS) {
		stuck(r, now);
	}

	r->due = -1;
	if (r->resetting && r->flip_since < 0 && now >= r->next_reset) {
		action = SG_RECOVER_RESET;
	} else if (r->fails && !r->resetting) {
		action = SG_RECOVER_FRAME;
	}
	*wait = sg_recover_wait(r, now, boot);
	return action;
}
