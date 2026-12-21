#ifndef NL_LEGACY_PENDING_H
#define NL_LEGACY_PENDING_H

/* Listener-local partial requests. Only fragmented requests leave the reusable
 * scratch buffer; a different socket must never append to those bytes. */
#include <stdlib.h>
#include "netleaf.h"

typedef struct nl_pending {
    int fd;
    nl_buffer_t *req;
    struct nl_pending *next;
} nl_pending_t;

static inline nl_buffer_t *nl_pending_take(nl_pending_t **head, int fd) {
    while (*head) {
        nl_pending_t *p = *head;
        if (p->fd == fd) {
            nl_buffer_t *req = p->req;
            *head = p->next;
            free(p);
            return req;
        }
        head = &p->next;
    }
    return NULL;
}

static inline int nl_pending_save(nl_pending_t **head, int fd, nl_buffer_t **scratch) {
    nl_pending_t *p = malloc(sizeof(*p));
    if (!p) return -1;
    p->fd = fd;
    p->req = *scratch;
    p->next = *head;
    *head = p;
    *scratch = NULL;
    return 0;
}

static inline void nl_pending_clear(nl_pending_t **head) {
    while (*head) nl_buffer_destroy(nl_pending_take(head, (*head)->fd));
}
#endif
