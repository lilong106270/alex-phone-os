/* pna.h - PNA-S1: Private Network Access subset.
 * Hooks shared by ui.c / jsrun.c / iframe.c into pna.c. */
#ifndef ALEX_PNA_H
#define ALEX_PNA_H

/* address spaces, ranked by privateness */
enum {
    PNA_UNKNOWN = 0, /* non-http(s): never gated */
    PNA_PUBLIC = 1,
    PNA_PRIVATE = 2,
    PNA_LOCAL = 3
};

/* classify a URL by its host (literal IP ranges,
 * localhost, *.local; any other hostname is public -
 * DNS results are not classified, stated) */
int pna_url_space(const char *url);
const char *pna_space_name(int space);
/* 1 when target is more private than initiator */
int pna_more_private(const char *initiator_url,
                     const char *target_url);

/* document lifecycle: install the page address space
 * beside coop_page_begin, before the parse */
void pna_page_begin(const char *url);
int pna_page_space(void);
/* no-cors embed gate (img/script/style/media/poster):
 * a more-private target than the page is refused
 * before any request is sent (serial marker).
 * Returns 1 = allowed, 0 = blocked. */
int pna_allow_subresource(const char *kind,
                          const char *url);
/* 1 when the response header block carries
 * Access-Control-Allow-Private-Network: true */
int pna_header_allow(const char *hdrs, int hlen);

#endif
