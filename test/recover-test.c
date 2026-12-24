/* make test-recover: when a display driver has stopped completing frames, and
 * when it has not (recover.c), in simulated time. Mutants, each must fail:
 * SG_MUTANT_RECOVER_COUNT_SLEEP, SG_MUTANT_RECOVER_NO_BACKOFF. */
#include <stdio.h>
#include <string.h>

#include "../recover.h"

static int fails;
#define CHECK(c, what)                                                                                                 \
	do {                                                                                                           \
		printf("%s  %s\n", (c) ? "PASS" : "FAIL", what);                                                       \
		if (!(c))                                                                                              \
			fails++;                                                                                       \
	} while (0)

/* A display: a frame wanted every `every` ms (0: idle), completed `latency`
 * ms after the driver takes it. */
struct sim {
	struct sg_recover r;
	int64_t now, slept, timer; /* timer: -1 off */
	int64_t frame_done, next_frame;
	int64_t every, latency;
	bool lose, refuse, reset_fails, reset_loses; /* the driver's faults */
	bool reset_cures;
	int resets, recovered;
	int64_t reset_at[64];
};

static void
sim_init(struct sim *s, int64_t every, int64_t latency)
{
	*s = (struct sim){.now = 1000000, .slept = 5000000, .timer = -1, .frame_done = -1, .every = every,
			  .latency = latency, .reset_cures = true};
	s->next_frame = s->now;
	sg_recover_init(&s->r);
}

static void
arm(struct sim *s)
{
	int64_t w = sg_recover_wait(&s->r, s->now, s->now + s->slept);
	s->timer = w ? s->now + w : -1;
}

static void
frame(struct sim *s)
{
	if (s->refuse) {
		sg_recover_refused(&s->r, s->now);
	} else {
		sg_recover_committed(&s->r, s->now);
		s->frame_done = s->lose ? INT64_MAX : s->now + s->latency;
	}
	arm(s);
}

static void
step(struct sim *s)
{
	if (s->frame_done >= 0 && s->now >= s->frame_done) {
		s->frame_done = -1;
		s->recovered += sg_recover_completed(&s->r, s->now) > 0;
		arm(s);
	}
	if (s->timer >= 0 && s->now >= s->timer) {
		int64_t wait;
		enum sg_recover_action a = sg_recover_poll(&s->r, s->now, s->now + s->slept, &wait);
		if (a == SG_RECOVER_RESET) {
			if (s->resets < 64) {
				s->reset_at[s->resets] = s->now;
			}
			s->resets++;
			if (s->reset_cures) {
				s->lose = s->refuse = false;
			}
			if (!s->reset_fails) {
				s->frame_done = s->reset_loses ? INT64_MAX : s->now + s->latency;
			}
			sg_recover_tried(&s->r, s->now, !s->reset_fails);
			arm(s);
		} else {
			s->timer = wait ? s->now + wait : -1;
			if (a == SG_RECOVER_FRAME && s->frame_done < 0) {
				frame(s);
			}
		}
	}
	if (s->every && s->frame_done < 0 && s->now >= s->next_frame) {
		s->next_frame = s->now + s->every;
		frame(s);
	}
}

static void
run(struct sim *s, int64_t ms)
{
	for (int64_t end = s->now + ms; s->now < end; s->now++) {
		step(s);
	}
}

int
main(void)
{
	struct sim s;

	/* nothing wrong: no reset */
	sim_init(&s, 0, 0);
	run(&s, 600000);
	CHECK(!s.resets && s.timer < 0, "an idle screen: no reset, and no timer at all");
	sim_init(&s, 7, 7);
	run(&s, 600000);
	CHECK(!s.resets, "144 frames a second for ten minutes: no reset");
	sim_init(&s, 1000, 1500);
	run(&s, 600000);
	CHECK(!s.resets, "software rendering at 1.5 s a frame: no reset");
	sim_init(&s, 61000, 16);
	run(&s, 600000);
	CHECK(!s.resets, "one frame a minute (the clock): no reset");

	/* refused now and then, as a busy driver does */
	sim_init(&s, 7, 7);
	for (int i = 0; i < 300; i++) {
		s.refuse = true;
		run(&s, 300);
		s.refuse = false;
		run(&s, 700);
	}
	CHECK(!s.resets, "frames refused for 0.3 s of every second: no reset");
	sim_init(&s, 0, 16);
	s.refuse = true;
	frame(&s);
	s.refuse = false;
	run(&s, 5000);
	CHECK(!s.resets && s.r.fails == 0 && s.timer < 0, "one refused frame on a still screen is drawn again, no reset");

	/* asleep with a frame under way, longer than any wait */
	sim_init(&s, 0, 16);
	s.lose = true;
	frame(&s);
	run(&s, 1900);
	s.slept += 3600000;
	s.frame_done = s.now + 1500; /* the display takes a while to wake */
	run(&s, 20000);
	CHECK(!s.resets, "asleep for an hour with a frame under way, completed 1.5 s after waking: no reset");

	/* this program not running for 10 s; the completion is there to be read */
	sim_init(&s, 0, 16);
	s.lose = true;
	frame(&s);
	run(&s, 1000);
	s.now += 10000;
	arm(&s); /* some other event first */
	s.timer = s.now;
	{
		int64_t w;
		enum sg_recover_action a = sg_recover_poll(&s.r, s.now, s.now + s.slept, &w);
		CHECK(a == SG_RECOVER_NONE, "the timer read before the completion after a stall: looks again, no reset");
		s.timer = s.now + w;
		s.frame_done = s.now + 5;
	}
	run(&s, 20000);
	CHECK(!s.resets, "...and none after it either");

	/* switched away with a frame under way and frames refused */
	sim_init(&s, 0, 16);
	s.lose = true;
	frame(&s);
	run(&s, 1000);
	sg_recover_pause(&s.r);
	arm(&s);
	s.frame_done = -1;
	run(&s, 60000);
	CHECK(!s.resets && s.timer < 0, "another virtual terminal shown, a frame under way: no reset");

	/* a lost completion */
	sim_init(&s, 7, 7);
	run(&s, 1000);
	s.lose = true;
	int64_t t = s.now;
	run(&s, 60000);
	CHECK(s.resets == 1 && s.recovered == 1, "a lost completion: one reset, and frames again");
	CHECK(s.reset_at[0] - t >= 2000 && s.reset_at[0] - t <= 2500, "...2 to 2.5 s after it");

	/* EINVAL from then on, until the mode is set again */
	sim_init(&s, 14, 7);
	run(&s, 1000);
	s.refuse = true;
	t = s.now;
	run(&s, 60000);
	CHECK(s.resets == 1 && s.recovered == 1, "every frame refused: one reset, and frames again");
	CHECK(s.reset_at[0] - t >= 1000 && s.reset_at[0] - t <= 1300, "...1 to 1.3 s after the first");
	sim_init(&s, 0, 16);
	s.refuse = true;
	frame(&s);
	run(&s, 60000);
	CHECK(s.resets == 1 && s.recovered == 1, "...also when nothing on the screen moves");

	/* the reset refused too, for good */
	sim_init(&s, 14, 7);
	s.refuse = s.reset_fails = true;
	s.reset_cures = false;
	run(&s, 600000);
	printf("      resets after (ms):");
	for (int i = 1; i < s.resets && i < 12; i++) {
		printf(" %lld", (long long)(s.reset_at[i] - s.reset_at[i - 1]));
	}
	printf("\n");
	bool growing = s.resets > 8;
	for (int i = 2; i < s.resets && i < 64; i++) {
		int64_t a = s.reset_at[i - 1] - s.reset_at[i - 2], b = s.reset_at[i] - s.reset_at[i - 1];
		growing &= b >= 2 * a - 5 || b >= SG_RECOVER_BACKOFF_MAX_MS;
	}
	CHECK(growing && s.resets < 20, "resets that fail are tried again after 1, 2, 4 ... 60 s, without end");
	s.reset_fails = false;
	s.reset_cures = true;
	run(&s, 61000);
	CHECK(s.recovered == 1, "...and the display is back within a minute of the driver");

	/* taken, but shows nothing */
	sim_init(&s, 14, 7);
	s.lose = s.reset_loses = true;
	s.reset_cures = false;
	run(&s, 600000);
	CHECK(s.resets > 5 && s.resets < 20, "resets taken that show nothing: tried again, further and further apart");

	/* stuck again right after each reset: no flicker storm */
	sim_init(&s, 14, 7);
	for (int i = 0; i < 600; i++) {
		s.lose = true;
		run(&s, 1000);
	}
	CHECK(s.resets > 5 && s.resets < 25, "stuck again right after every reset: further and further apart");
	/* and a fault long after the last is a new one */
	s.lose = false;
	run(&s, 200000);
	s.lose = true;
	t = s.now;
	int before = s.resets;
	run(&s, 3000);
	CHECK(s.resets == before + 1 && s.r.attempts == 1, "a fault minutes after the last one: at once again");

	/* turned off by the person while stuck */
	sim_init(&s, 14, 7);
	s.refuse = s.reset_fails = true;
	s.reset_cures = false;
	run(&s, 10000);
	before = s.resets;
	s.every = 0;
	sg_recover_cancel(&s.r);
	arm(&s);
	run(&s, 600000);
	CHECK(s.resets == before, "turned off while stuck: no more resets");

	printf("RESULT: %s\n", fails ? "FAIL" : "PASS");
	return fails != 0;
}
