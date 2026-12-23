#ifndef ZP100_PRIORITY_H
#define ZP100_PRIORITY_H
int priority_parse(const char *order, char out[5][16]);
int priority_rank(const char *order, const char *source);
int priority_may_take(const char *order, const char *owner, const char *requester);
#endif
