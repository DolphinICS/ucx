/*
 * Copyright (C) Dolphin Interconnect Solutions AS, 2025-2026. ALL RIGHTS RESERVED.
 * See file LICENSE for terms.
 */

#ifndef UCT_SISCI_EP_H
#define UCT_SISCI_EP_H

#include "sisci_iface.h"

#include <uct/base/uct_iface.h>


/* How far a connecting EP is, see uct_sisci_ep_progress_connect */
typedef enum {
    UCT_SISCI_EP_CONN_QUEUED,   /* Behind other EPs in connecting_eps */
    UCT_SISCI_EP_CONN_SENDING,  /* Trying to send the connection request */
    UCT_SISCI_EP_CONN_WAITING,  /* Request in the peer's inbox, waiting for the
                                * answer. The peer may accept and write the
                                * ctl slot. */
    UCT_SISCI_EP_CONN_ACCEPTED, /* The peer accepted and writes the ctl slot.
                                * Kept after the receive segment is mapped. */
    UCT_SISCI_EP_CONN_REFUSED   /* The peer refused, and never wrote the ctl
                                * slot */
} uct_sisci_ep_conn_step_t;

/* An EP to one peer iface. What it holds, and where each part lives:
 * - ctl slot (ep_conn_index): local, in this iface's ctl segment. The peer
 *   maps it and writes acks into it.
 * - inbox slot (inbox_*): remote. This iface's slot in the peer iface's
 *   inbox, where the connection request goes and the peer's answer comes
 *   back. Mapped only during the handshake for a brief information exchange.
 * - receive segment (remote_seg_*, remote_segment): remote, created by the
 *   peer iface for this EP. The AM ring this EP writes packets into.
 * The peer's side of the connection is a connection descriptor in its
 * iface's sci_cds, not an EP. */
typedef struct {
    uct_base_ep_t        super;
    unsigned int         remote_seg_id;
    sci_remote_segment_t remote_segment;
    sci_map_t            remote_seg_map;
    volatile uint8_t     *remote_seg_buf;
    unsigned int         ep_conn_index;
    unsigned int         remote_node_id;
    uint64_t             ep_conn_seq_num;

    /* Queue of pending send requests for this endpoint. Requests are added here
     * when the flow-control window is full and drained by iface progress. */
    ucs_arbiter_group_t  pending_q;

    /* UCS_INPROGRESS until the peer answers the connection request and
     * remote_segment is mapped, then UCS_OK, or the error that failed it. AM
     * sends need it; put and get only need the rkey. */
    ucs_status_t         conn_status;
    /* Used to reach remote iface. Matches uct_sisci_iface_addr_t */
    unsigned int         remote_interrupt_no;
    unsigned int         remote_inbox_seg_id;
    /* Handshake step while conn_status is UCS_INPROGRESS */
    uct_sisci_ep_conn_step_t conn_step;
    /* When to give up on the handshake. Set when sending starts. */
    ucs_time_t           conn_deadline;
    /* This iface's slot in the peer's inbox, where the connection request
     * went. Mapped while waiting for the answer. NULL when not mapped. */
    sci_remote_segment_t inbox_segment;
    sci_map_t            inbox_map;
    volatile uct_sisci_inbox_slot_t *inbox_slot;
    /* In the iface's connecting_eps while conn_status is UCS_INPROGRESS */
    ucs_list_link_t      conn_list;

    /* Whether the peer is still there. For ep_is_connected. Set at EP
     * creation and cleared by the SISCI disconnect callback on remote_segment.
     * volatile because the callback runs on the SISCI callback thread. */
    volatile int         is_connected;
} uct_sisci_ep_t;


UCS_CLASS_DECLARE_NEW_FUNC(uct_sisci_ep_t, uct_ep_t, const uct_ep_params_t*);
UCS_CLASS_DECLARE_DELETE_FUNC(uct_sisci_ep_t, uct_ep_t);

ucs_status_t uct_sisci_ep_progress_connect(uct_sisci_ep_t *ep);

ucs_status_t uct_sisci_ep_flush(uct_ep_h tl_ep, unsigned flags,
                               uct_completion_t *comp);

ucs_status_t uct_sisci_ep_pending_add(uct_ep_h tl_ep, uct_pending_req_t *req,
                                      unsigned flags);

void uct_sisci_ep_pending_purge(uct_ep_h tl_ep, uct_pending_purge_callback_t cb,
                                void *arg);

ucs_status_t uct_sisci_ep_am_short(uct_ep_h tl_ep, uint8_t id, uint64_t header,
                                   const void *payload, unsigned length);

ssize_t uct_sisci_ep_am_bcopy(uct_ep_h tl_ep, uint8_t id,
                              uct_pack_callback_t pack_cb, void *arg,
                              unsigned flags);

ucs_status_t uct_sisci_ep_am_zcopy(uct_ep_h ep, uint8_t id, const void *header,
                                   unsigned header_length, const uct_iov_t *iov,
                                   size_t iovcnt, unsigned flags,
                                   uct_completion_t *comp);

ucs_status_t uct_sisci_ep_put_short(uct_ep_h tl_ep, const void *buffer,
                                    unsigned length, uint64_t remote_addr,
                                    uct_rkey_t rkey);

ucs_status_t uct_sisci_ep_am_short_iov(uct_ep_h tl_ep, uint8_t id,
                                       const uct_iov_t *iov, size_t iovcnt);

ssize_t uct_sisci_ep_put_bcopy(uct_ep_h ep, uct_pack_callback_t pack_cb,
                               void *arg, uint64_t remote_addr,
                               uct_rkey_t rkey);

ucs_status_t uct_sisci_ep_put_zcopy(uct_ep_h tl_ep, const uct_iov_t *iov,
                                    size_t iovcnt, uint64_t remote_addr,
                                    uct_rkey_t rkey, uct_completion_t *comp);

ucs_status_t uct_sisci_ep_get_zcopy(uct_ep_h tl_ep, const uct_iov_t *iov,
                                    size_t iovcnt, uint64_t remote_addr,
                                    uct_rkey_t rkey, uct_completion_t *comp);

ucs_status_t uct_sisci_ep_get_short(uct_ep_h tl_ep, void *buffer,
                                    unsigned length, uint64_t remote_addr,
                                    uct_rkey_t rkey);

ucs_status_t uct_sisci_ep_get_bcopy(uct_ep_h ep,
                                    uct_unpack_callback_t unpack_cb, void *arg,
                                    size_t length, uint64_t remote_addr,
                                    uct_rkey_t rkey, uct_completion_t *comp);

#endif
