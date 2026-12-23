/* Which session slot a new Cast connection gets.
 *
 * Several senders hold a Cast connection at once: Music Assistant and Home Assistant's
 * Cast integration both stay connected to every device. With one slot, each new
 * connection closed the other's session and the two knocked each other off every few
 * seconds, so no LAUNCH or LOAD ever got through. */
#ifndef CAST_SLOTS_H
#define CAST_SLOTS_H

struct cast_slot_info {
	int in_use;       /* the slot holds a connection */
	int handshaking;  /* its TLS handshake has not finished */
	int owns_media;   /* it loaded media that is loading, loaded or playing */
	long long since_ms; /* handshake start while handshaking, else last message */
};

enum { CAST_SLOT_TURN_AWAY = -1 };

/* Returns the slot for the newcomer, or CAST_SLOT_TURN_AWAY. *evict is set when the
 * slot still holds a session that must be closed first.
 *
 * A handshake costs about 2 s of RSA on this CPU, so while one is in progress (and not
 * yet timed out) newcomers are turned away and retry: Chrome opens connections in pairs.
 * A free slot is used next. With every slot taken, the idle session heard from least
 * recently is closed. A session that owns the media is never closed for a newcomer. */
static inline int cast_pick_slot(const struct cast_slot_info *s, int n, long long now_ms,
				 long long handshake_ms, int *evict)
{
	int i;
	int free_slot = -1;
	int oldest = -1;

	*evict = 0;
	for (i = 0; i < n; i++) {
		if (!s[i].in_use) {
			if (free_slot < 0)
				free_slot = i;
			continue;
		}
		if (s[i].handshaking) {
			if (now_ms - s[i].since_ms < handshake_ms)
				return CAST_SLOT_TURN_AWAY;
			continue; /* timed out: the main loop closes it */
		}
		if (s[i].owns_media)
			continue;
		if (oldest < 0 || s[i].since_ms < s[oldest].since_ms)
			oldest = i;
	}
	if (free_slot >= 0)
		return free_slot;
	if (oldest >= 0) {
		*evict = 1;
		return oldest;
	}
	return CAST_SLOT_TURN_AWAY;
}

#endif
