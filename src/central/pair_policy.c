/**
 * @file    pair_policy.c
 * @brief   Bonding policy with no Zephyr dependency (step R8). See
 *          pair_policy.h.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#include <errno.h>
#include <string.h>

#include "pair_policy.h"

static bool prv_addr_eq(const uint8_t *a, uint8_t at, const uint8_t *b,
                        uint8_t bt)
{
    return (at == bt) && (memcmp(a, b, 6U) == 0);
}

/* ---- What a link end means --------------------------------------------- */

pp_action_t pp_on_link_end(bool secured, uint8_t sec_err, uint8_t hci_reason,
                           uint8_t *pair_error)
{
    pp_action_t act = PP_ACT_NONE;
    uint8_t     pe  = PP_ERR_NONE;

    if (secured)
    {
        /* Encrypted at least once: an ordinary link loss. */
    }
    else if (hci_reason == PP_HCI_CONN_FAIL)
    {
        /* Filtered out by the node's accept list. Pairing, started at once,
         * fails first with "unspecified" (9, seen in R8): the reason is
         * the real cause. */
        act = PP_ACT_BACKOFF;
        pe  = PP_ERR_NO_CONN;
    }
    else if (sec_err == PP_ERR_KEY_MISSING)
    {
        /* The node dropped its bond: pair again (works only in its
         * window; then a refusal backs off). Once: the receiver's bond is
         * gone after this, so the next failure cannot be key missing. */
        act = PP_ACT_REPAIR;
        pe  = sec_err;
    }
    else if (sec_err != 0U)
    {
        act = PP_ACT_BACKOFF;   /* pairing refused, or another failure */
        pe  = sec_err;
    }
    else
    {
        /* Lost before security finished (node reset): try again. */
    }
    if (pair_error != NULL)
    {
        *pair_error = pe;
    }
    return act;
}

/* ---- Back-off ---------------------------------------------------------- */

static bool prv_ended(const pp_refused_t *e, uint32_t now_ms)
{
    return (now_ms - e->since_ms) >= PP_BACKOFF_MS;
}

void pp_backoff_init(pp_backoff_t *b)
{
    if (b != NULL)
    {
        (void)memset(b, 0, sizeof(*b));
    }
}

void pp_refuse(pp_backoff_t *b, uint8_t node_id, const uint8_t *addr,
               uint8_t addr_type, uint8_t pair_error, uint32_t now_ms)
{
    pp_refused_t *e = NULL;
    uint32_t      i;

    if ((b == NULL) || (addr == NULL))
    {
        return;
    }
    for (i = 0U; (i < PP_REFUSED_MAX) && (e == NULL); i++)
    {
        if (b->e[i].used &&
            prv_addr_eq(b->e[i].addr, b->e[i].addr_type, addr, addr_type))
        {
            e = &b->e[i];
        }
    }
    for (i = 0U; (i < PP_REFUSED_MAX) && (e == NULL); i++)
    {
        if (!b->e[i].used || prv_ended(&b->e[i], now_ms))
        {
            e = &b->e[i];
        }
    }
    if (e == NULL)
    {
        /* Full: the oldest, the one nearest the end of its back-off. */
        e = &b->e[0];
        for (i = 1U; i < PP_REFUSED_MAX; i++)
        {
            if ((now_ms - b->e[i].since_ms) > (now_ms - e->since_ms))
            {
                e = &b->e[i];
            }
        }
    }
    e->used       = true;
    e->node_id    = node_id;
    (void)memcpy(e->addr, addr, 6U);
    e->addr_type  = addr_type;
    e->pair_error = pair_error;
    e->since_ms   = now_ms;
}

bool pp_blocked(pp_backoff_t *b, const uint8_t *addr, uint8_t addr_type,
                uint32_t now_ms)
{
    bool     blocked = false;
    uint32_t i;

    if ((b == NULL) || (addr == NULL))
    {
        return false;
    }
    for (i = 0U; i < PP_REFUSED_MAX; i++)
    {
        if (b->e[i].used &&
            prv_addr_eq(b->e[i].addr, b->e[i].addr_type, addr, addr_type))
        {
            if (prv_ended(&b->e[i], now_ms))
            {
                b->e[i].used = false;
            }
            else
            {
                blocked = true;
            }
        }
    }
    return blocked;
}

void pp_clear(pp_backoff_t *b, const uint8_t *addr, uint8_t addr_type)
{
    uint32_t i;

    if (b == NULL)
    {
        return;
    }
    for (i = 0U; i < PP_REFUSED_MAX; i++)
    {
        if ((addr == NULL) ||
            prv_addr_eq(b->e[i].addr, b->e[i].addr_type, addr, addr_type))
        {
            b->e[i].used = false;
        }
    }
}

size_t pp_refused_list(pp_backoff_t *b, uint32_t now_ms, pp_refused_t *out,
                       size_t cap)
{
    size_t   n = 0U;
    uint32_t i;

    if ((b == NULL) || (out == NULL))
    {
        return 0U;
    }
    for (i = 0U; i < PP_REFUSED_MAX; i++)
    {
        if (b->e[i].used && prv_ended(&b->e[i], now_ms))
        {
            b->e[i].used = false;
        }
        if (b->e[i].used && (n < cap))
        {
            out[n] = b->e[i];
            n++;
        }
    }
    return n;
}

/* ---- node_id last seen -------------------------------------------------- */

void pp_seen_init(pp_seen_t *s)
{
    if (s != NULL)
    {
        (void)memset(s, 0, sizeof(*s));
    }
}

bool pp_seen_note(pp_seen_t *s, const uint8_t *addr, uint8_t addr_type,
                  uint8_t node_id)
{
    pp_seen_entry_t *e = NULL;
    uint32_t         i;

    if ((s == NULL) || (addr == NULL))
    {
        return false;
    }
    for (i = 0U; (i < PP_SEEN_MAX) && (e == NULL); i++)
    {
        if (s->e[i].used &&
            prv_addr_eq(s->e[i].addr, s->e[i].addr_type, addr, addr_type))
        {
            e = &s->e[i];
        }
    }
    if ((e != NULL) && (e->node_id == node_id))
    {
        return false;   /* known already */
    }
    for (i = 0U; (i < PP_SEEN_MAX) && (e == NULL); i++)
    {
        if (!s->e[i].used)
        {
            e = &s->e[i];
        }
    }
    if (e == NULL)
    {
        e       = &s->e[s->next];
        s->next = (s->next + 1U) % PP_SEEN_MAX;
    }
    e->used      = true;
    (void)memcpy(e->addr, addr, 6U);
    e->addr_type = addr_type;
    e->node_id   = node_id;
    return true;
}

uint8_t pp_seen_id(const pp_seen_t *s, const uint8_t *addr,
                   uint8_t addr_type)
{
    uint8_t  id = 0U;
    uint32_t i;

    if ((s == NULL) || (addr == NULL))
    {
        return 0U;
    }
    for (i = 0U; (i < PP_SEEN_MAX) && (id == 0U); i++)
    {
        if (s->e[i].used &&
            prv_addr_eq(s->e[i].addr, s->e[i].addr_type, addr, addr_type))
        {
            id = s->e[i].node_id;
        }
    }
    return id;
}

bool pp_seen_forget(pp_seen_t *s, const uint8_t *addr, uint8_t addr_type)
{
    bool     changed = false;
    uint32_t i;

    if (s == NULL)
    {
        return false;
    }
    for (i = 0U; i < PP_SEEN_MAX; i++)
    {
        if (s->e[i].used &&
            ((addr == NULL) ||
             prv_addr_eq(s->e[i].addr, s->e[i].addr_type, addr, addr_type)))
        {
            s->e[i].used = false;
            changed      = true;
        }
    }
    return changed;
}

size_t pp_seen_store(const pp_seen_t *s, uint8_t *out, size_t cap)
{
    size_t   o = 1U;
    uint8_t  n = 0U;
    uint32_t i;

    if ((s == NULL) || (out == NULL) || (cap < PP_SEEN_STORE_MAX))
    {
        return 0U;
    }
    for (i = 0U; i < PP_SEEN_MAX; i++)
    {
        if (s->e[i].used)
        {
            (void)memcpy(&out[o], s->e[i].addr, 6U);
            out[o + 6U] = s->e[i].addr_type;
            out[o + 7U] = s->e[i].node_id;
            o += PP_SEEN_ENTRY_LEN;
            n++;
        }
    }
    out[0] = n;
    return o;
}

int32_t pp_seen_load(pp_seen_t *s, const uint8_t *in, size_t len)
{
    size_t   o = 1U;
    uint32_t i;

    if (s == NULL)
    {
        return -EINVAL;
    }
    pp_seen_init(s);
    if ((in == NULL) || (len < 1U) || (in[0] > PP_SEEN_MAX) ||
        (len != (1U + ((size_t)in[0] * PP_SEEN_ENTRY_LEN))))
    {
        return -EINVAL;
    }
    for (i = 0U; i < (uint32_t)in[0]; i++)
    {
        s->e[i].used      = true;
        (void)memcpy(s->e[i].addr, &in[o], 6U);
        s->e[i].addr_type = in[o + 6U];
        s->e[i].node_id   = in[o + 7U];
        o += PP_SEEN_ENTRY_LEN;
    }
    s->next = in[0] % PP_SEEN_MAX;
    return 0;
}
