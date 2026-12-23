/* Host test for cast_pick_slot(): make HOST=1 zp100-cast-slots-test && ./zp100-cast-slots-test */
#include <stdio.h>
#include <string.h>

#include "cast_slots.h"

static int fails;

#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); fails++; } } while (0)

int main(void)
{
	struct cast_slot_info s[4];
	int ev;

	memset(s, 0, sizeof s);
	CHECK(cast_pick_slot(s, 4, 1000, 15000, &ev) == 0 && ev == 0);

	/* Music Assistant connected; Home Assistant connects: second slot, nobody closed. */
	s[0].in_use = 1; s[0].since_ms = 1000;
	CHECK(cast_pick_slot(s, 4, 5000, 15000, &ev) == 1 && ev == 0);

	/* A handshake in progress turns newcomers away... */
	s[1].in_use = 1; s[1].handshaking = 1; s[1].since_ms = 5000;
	CHECK(cast_pick_slot(s, 4, 6000, 15000, &ev) == CAST_SLOT_TURN_AWAY);
	/* ...until it times out. */
	CHECK(cast_pick_slot(s, 4, 21000, 15000, &ev) == 2 && ev == 0);
	s[1].handshaking = 0; s[1].since_ms = 7000;

	/* All four taken: the idle one heard from least recently goes. */
	s[2].in_use = 1; s[2].since_ms = 9000;
	s[3].in_use = 1; s[3].since_ms = 8000;
	s[0].since_ms = 9500;
	CHECK(cast_pick_slot(s, 4, 10000, 15000, &ev) == 1 && ev == 1);

	/* The session that owns the media is never closed for a newcomer. */
	s[1].owns_media = 1;
	CHECK(cast_pick_slot(s, 4, 10000, 15000, &ev) == 3 && ev == 1);

	/* Every slot owns media or is the player: turn away. */
	s[0].owns_media = s[2].owns_media = s[3].owns_media = 1;
	CHECK(cast_pick_slot(s, 4, 10000, 15000, &ev) == CAST_SLOT_TURN_AWAY);

	if (fails) {
		printf("%d check(s) failed\n", fails);
		return 1;
	}
	printf("ALL_CAST_SLOT_TESTS_PASSED\n");
	return 0;
}
