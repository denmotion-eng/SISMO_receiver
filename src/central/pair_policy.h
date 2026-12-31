/**
 * @file    pair_policy.h
 * @brief   Bonding policy with no Zephyr dependency (step R8, SISMO_node
 *          docs/security.md 5): what a link that ended during its set-up
 *          means (pair again, back off, nothing), the nodes in their 60 s
 *          back-off, and the node_id last seen at each bonded address.
 *          Host-tested on native_sim.
 *
 * Style: BARR-C naming, MISRA-inspired subset.
 */

#ifndef PAIR_POLICY_H
#define PAIR_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** A refused node is not tried again for this long. */
#define PP_BACKOFF_MS       (60000U)
/** Nodes kept in the back-off table (R_GET_STATUS refused entries). */
#define PP_REFUSED_MAX      (4U)
/** Bonded addresses whose node_id is remembered (the receiver's bonds). */
#define PP_SEEN_MAX         (8U)

/** pair_error: none. */
#define PP_ERR_NONE         (0U)
/** pair_error: Zephyr BT_SECURITY_ERR_PIN_OR_KEY_MISSING (checked in
 *  central.c): the node has lost its bond with the receiver. */
#define PP_ERR_KEY_MISSING  (2U)
/** pair_error: the connection was never established (the node filters the
 *  receiver out: it has no bond with it). */
#define PP_ERR_NO_CONN      (0xFEU)
/** R_UNPAIR address type: every bond. */
#define PP_UNPAIR_ALL       (0xFFU)
/** HCI reason "connection failed to be established". */
#define PP_HCI_CONN_FAIL    (0x3EU)

/* ---- What a link end means --------------------------------------------- */

typedef enum
{
    PP_ACT_NONE    = 0,   /**< Nothing: reconnect as usual              */
    PP_ACT_REPAIR  = 1,   /**< Key missing: the receiver's bond for the
                               node is deleted, then it pairs again      */
    PP_ACT_BACKOFF = 2    /**< Refused: not tried again for 60 s        */
} pp_action_t;

/**
 * A link ended.
 * @param secured     The link reached encryption.
 * @param sec_err     The security error seen on it (Zephyr bt_security_err),
 *                    0 if none.
 * @param hci_reason  The disconnect reason.
 * @param pair_error  Set to what R_NODE_STATE reports: 0, sec_err, or
 *                    PP_ERR_NO_CONN.
 */
pp_action_t pp_on_link_end(bool secured, uint8_t sec_err, uint8_t hci_reason,
                           uint8_t *pair_error);

/* ---- Back-off ---------------------------------------------------------- */

typedef struct
{
    bool     used;
    uint8_t  node_id;
    uint8_t  addr[6];
    uint8_t  addr_type;   /**< 0 public, 1 random */
    uint8_t  pair_error;
    uint32_t since_ms;
} pp_refused_t;

typedef struct
{
    pp_refused_t e[PP_REFUSED_MAX];
} pp_backoff_t;

void pp_backoff_init(pp_backoff_t *b);

/** A node was refused: start (or restart) its back-off. When full, the
 *  entry closest to its end is replaced. */
void pp_refuse(pp_backoff_t *b, uint8_t node_id, const uint8_t *addr,
               uint8_t addr_type, uint8_t pair_error, uint32_t now_ms);

/** True while the address is in its back-off; an entry past its end is
 *  dropped. */
bool pp_blocked(pp_backoff_t *b, const uint8_t *addr, uint8_t addr_type,
                uint32_t now_ms);

/** Forget the address (secured, or R_UNPAIR); NULL forgets every one. */
void pp_clear(pp_backoff_t *b, const uint8_t *addr, uint8_t addr_type);

/** Drop the ended entries and copy the others. @return how many. */
size_t pp_refused_list(pp_backoff_t *b, uint32_t now_ms, pp_refused_t *out,
                       size_t cap);

/* ---- node_id last seen at a bonded address (R_GET_BONDS) --------------- */

typedef struct
{
    bool    used;
    uint8_t addr[6];
    uint8_t addr_type;
    uint8_t node_id;
} pp_seen_entry_t;

typedef struct
{
    uint32_t        next;   /**< replaced next when full */
    pp_seen_entry_t e[PP_SEEN_MAX];
} pp_seen_t;

void pp_seen_init(pp_seen_t *s);

/** A secured link to node_id at this address.
 *  @return true if the table changed (save it). */
bool pp_seen_note(pp_seen_t *s, const uint8_t *addr, uint8_t addr_type,
                  uint8_t node_id);

/** @return the node_id last seen at the address, 0 if not known. */
uint8_t pp_seen_id(const pp_seen_t *s, const uint8_t *addr,
                   uint8_t addr_type);

/** Forget the address (its bond was deleted); NULL forgets every one.
 *  @return true if the table changed (save it). */
bool pp_seen_forget(pp_seen_t *s, const uint8_t *addr, uint8_t addr_type);

/** Stored form (settings): u8 count, then count x (u8[6] addr, u8 type,
 *  u8 node_id). */
#define PP_SEEN_ENTRY_LEN   (8U)
#define PP_SEEN_STORE_MAX   (1U + (PP_SEEN_MAX * PP_SEEN_ENTRY_LEN))

/** @return the stored length, 0 if cap is too small. */
size_t pp_seen_store(const pp_seen_t *s, uint8_t *out, size_t cap);

/** From the stored form. @return 0, or -EINVAL (table left empty). */
int32_t pp_seen_load(pp_seen_t *s, const uint8_t *in, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* PAIR_POLICY_H */
