#include "priority.h"

#include <string.h>

static int known_name(const char *name)
{
	return strcmp(name, "sendspin") == 0 ||
	       strcmp(name, "airplay") == 0 ||
	       strcmp(name, "cast") == 0 ||
	       strcmp(name, "sonos") == 0 ||
	       strcmp(name, "linein") == 0;
}

int priority_parse(const char *order, char out[5][16])
{
	int i;
	const char *p;
	const char *start;
	size_t len;

	if (order == NULL || out == NULL)
		return -1;

	p = order;
	for (i = 0; i < 5; i++) {
		int j;

		start = p;
		while (*p != '\0' && *p != ',')
			p++;
		len = (size_t)(p - start);
		if (len == 0 || len >= 16)
			return -1;
		memcpy(out[i], start, len);
		out[i][len] = '\0';
		if (!known_name(out[i]))
			return -1;
		for (j = 0; j < i; j++) {
			if (strcmp(out[j], out[i]) == 0)
				return -1;
		}
		if (i < 4) {
			if (*p != ',')
				return -1;
			p++;
		} else if (*p != '\0') {
			return -1;
		}
	}
	return 0;
}

int priority_rank(const char *order, const char *source)
{
	char names[5][16];
	int i;

	if (source == NULL || priority_parse(order, names) != 0)
		return -1;
	for (i = 0; i < 5; i++) {
		if (strcmp(names[i], source) == 0)
			return i;
	}
	return -1;
}

int priority_may_take(const char *order, const char *owner, const char *requester)
{
	int req_rank;
	int own_rank;

	req_rank = priority_rank(order, requester);
	if (req_rank < 0)
		return 0;
	if (owner == NULL || owner[0] == '\0')
		return 1;
	own_rank = priority_rank(order, owner);
	if (own_rank < 0)
		return 0;
	return req_rank < own_rank ? 1 : 0;
}

#ifdef ZP100_PRIORITY_MAIN
#include <stdio.h>

int main(int argc, char **argv)
{
	if (argc < 2)
		return 1;

	if (strcmp(argv[1], "parse") == 0) {
		char out[5][16];

		if (argc != 3)
			return 1;
		return priority_parse(argv[2], out) == 0 ? 0 : 1;
	}

	if (strcmp(argv[1], "rank") == 0) {
		if (argc != 4)
			return 1;
		printf("%d\n", priority_rank(argv[2], argv[3]));
		return 0;
	}

	if (strcmp(argv[1], "may-take") == 0) {
		if (argc != 5)
			return 1;
		printf("%d\n", priority_may_take(argv[2], argv[3], argv[4]));
		return 0;
	}

	return 1;
}
#endif
