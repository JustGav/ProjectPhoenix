/*
 * sonos_upnp.h - SSDP and SOAP helpers for the zp100-sonos Sonos S1 player.
 */
#ifndef ZP100_SONOS_UPNP_H
#define ZP100_SONOS_UPNP_H

#include <stddef.h>

/* 1 if buf is an SSDP M-SEARCH whose ST this player answers, else 0.
 * udn is the player's own "RINCON_..." id (matched as "uuid:<udn>"); may be NULL. */
int sonos_ssdp_match(const char *buf, size_t n, const char *udn, char *st, size_t stsz);

/* Plan interface: 1 if buf is an M-SEARCH for a type this player answers. */
int sonos_ssdp_is_search(const char *buf, size_t n);

/* Parse a SOAPACTION header out of headers. On a known action write the
 * action name to out (and the service name, e.g. "AVTransport", to svc if
 * non-NULL) and return 0. Unknown or malformed: -1. */
int sonos_soap_parse(const char *headers, char *svc, size_t svcsz, char *out, size_t cap);

/* Plan interface: sonos_soap_parse without the service. */
int sonos_soap_action(const char *headers, char *out, size_t cap);

/* Copy the XML-unescaped text of the first <tag>...</tag> (namespace prefix
 * on the element allowed) in body to out. 0 if found, -1 if not. */
int sonos_xml_arg(const char *body, const char *tag, char *out, size_t cap);

/* XML-escape in into out (always NUL-terminated, truncated at a whole entity). */
void sonos_xml_escape(const char *in, char *out, size_t cap);

#endif
