/*
 * Copyright (C) Dolphin Interconnect Solutions AS, 2025-2026. ALL RIGHTS RESERVED.
 * See file LICENSE for terms.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "sisci_ep.h"
#include "sisci_md.h"
#include "sisci_api_helper.h"

#include <uct/base/uct_iov.inl>

/* Unmap this iface's slot in the peer's inbox, once the connection request
 * and answer are done with */
static void uct_sisci_ep_inbox_disconnect(uct_sisci_ep_t *ep)
{
    ep->inbox_slot = NULL;
    uct_sisci_segment_disconnect(ep->inbox_segment, ep->inbox_map);
}

/* Write a connection request into this iface's slot in the peer's inbox and
 * trigger the peer's connection interrupt. Returns UCS_ERR_BUSY, with the
 * reason in busy_reason, if that can't be done yet; the caller tries again on
 * a later call. Once the request is written, the EP keeps the slot mapped to
 * read the answer, and moves to UCT_SISCI_EP_CONN_WAITING. */
static ucs_status_t
uct_sisci_ep_send_conn_request(uct_sisci_ep_t *ep, const char **busy_reason)
{
    uct_sisci_iface_t *iface = ucs_derived_of(ep->super.super.iface,
                                              uct_sisci_iface_t);
    unsigned int slot_index  = (iface->device_addr / 4) *
                                       UCT_SISCI_MAX_IFACES_PER_NODE +
                               iface->local_index;
    volatile uct_sisci_inbox_slot_t *slot;
    sci_remote_interrupt_t req_interrupt;
    sci_remote_segment_t inbox_segment;
    uct_sisci_conn_req_t late_request;
    sci_map_t inbox_map;
    ucs_status_t status;
    sci_error_t sci_error;
    uint32_t state;

    SCIConnectInterrupt(iface->vdev_setup, &req_interrupt, ep->remote_node_id,
                        UCT_SISCI_LOCAL_ADAPTER_NO, ep->remote_interrupt_no,
                        SCI_INFINITE_TIMEOUT, UCT_SISCI_NO_FLAGS, &sci_error);
    if (sci_error != SCI_ERR_OK) {
        *busy_reason = SCIGetErrorString(sci_error);
        return UCS_ERR_BUSY;
    }

    /* Map this iface's slot in the peer's inbox, used to send the connection
     * request and read the peer's answer. Only mapped until the answer is
     * read. */
    status = uct_sisci_segment_try_connect(
            iface->vdev_setup, ep->remote_node_id, ep->remote_inbox_seg_id,
            slot_index * sizeof(*slot), sizeof(*slot), NULL, NULL,
            &inbox_segment, &inbox_map, (volatile void**)&slot, &sci_error);
    if (status == UCS_ERR_BUSY) {
        *busy_reason = SCIGetErrorString(sci_error);
        goto out_disconnect_interrupt;
    } else if (status != UCS_OK) {
        goto out_disconnect_interrupt;
    }

    /* See what this iface's previous request left in the slot. The new
     * request is only written after this check:
     * - REQUESTED: the peer hasn't answered it yet, so try again later.
     * - REFUSED: a late answer to an EP that gave up waiting. The peer never
     *   wrote that EP's ctl slot, so free the ctl slot now.
     * - ACCEPTED: also late, but needs nothing here. The peer closes that
     *   connection itself.
     * This costs one read over PCIe per request. */
    state = slot->state;
    if (state == UCT_SISCI_INBOX_REQUESTED) {
        *busy_reason = "the peer has not answered the previous request yet";
        status       = UCS_ERR_BUSY;
        goto out_disconnect_inbox;
    } else if (state == UCT_SISCI_INBOX_REFUSED) {
        late_request = slot->request;
        uct_sisci_iface_ctl_slot_refused(iface, &late_request);
    }

    /* Write the request: where this EP's ctl slot is, so the peer can map it
     * and write acks into it */
    slot->request.node_id        = iface->device_addr;
    slot->request.ctl_segment_id = iface->ctl_segment_id;
    slot->request.ep_conn_index  = ep->ep_conn_index;

    /* The peer checks the state first, so the request has to land before it */
    SCIFlush(NULL, UCT_SISCI_NO_FLAGS);
    slot->state = UCT_SISCI_INBOX_REQUESTED;
    SCIFlush(NULL, UCT_SISCI_NO_FLAGS);

    /* The answer comes back in the slot, so it stays mapped until it's read */
    ep->inbox_segment = inbox_segment;
    ep->inbox_map     = inbox_map;
    ep->inbox_slot    = slot;
    ep->conn_step     = UCT_SISCI_EP_CONN_WAITING;

    /* Runs uct_sisci_iface_conn_handler on the peer */
    SCITriggerInterrupt(req_interrupt, UCT_SISCI_NO_FLAGS, &sci_error);
    if (sci_error != SCI_ERR_OK) {
        ucs_error("SCITriggerInterrupt failed: %s",
                  SCIGetErrorString(sci_error));
        status = UCS_ERR_IO_ERROR;
    }

    goto out_disconnect_interrupt;

out_disconnect_inbox:
    uct_sisci_segment_disconnect(inbox_segment, inbox_map);
out_disconnect_interrupt:
    SCIDisconnectInterrupt(req_interrupt, UCT_SISCI_NO_FLAGS, &sci_error);
    if (sci_error != SCI_ERR_OK) {
        ucs_warn("SCIDisconnectInterrupt failed: %s",
                 SCIGetErrorString(sci_error));
    }

    return status;
}

/* Read the peer's answer from the inbox slot. Returns UCS_INPROGRESS while
 * there is none and the deadline hasn't passed. Once the answer is read, the
 * slot is FREE again and unmapped. */
static ucs_status_t uct_sisci_ep_read_answer(uct_sisci_ep_t *ep)
{
    volatile uct_sisci_inbox_slot_t *slot = ep->inbox_slot;
    ucs_status_t status;
    uint32_t state;

    /* Poll for the peer's answer: one read over PCIe per progress call */
    state = slot->state;
    if (state == UCT_SISCI_INBOX_REQUESTED) {
        if (ucs_get_time() < ep->conn_deadline) {
            return UCS_INPROGRESS;
        }

        /* Give up. If the answer still comes, the next request from this
         * iface finds it in the slot, see uct_sisci_ep_send_conn_request. */
        ucs_error("ep %p: no answer to connection request from node %u after"
                  " %d ms", ep, ep->remote_node_id,
                  UCT_SISCI_CONNECT_TIMEOUT_MS);
        uct_sisci_ep_inbox_disconnect(ep);
        return UCS_ERR_ENDPOINT_TIMEOUT;
    }

    if (state == UCT_SISCI_INBOX_ACCEPTED) {
        /* recv_seg_id was written before the state */
        ucs_memory_cpu_load_fence();
        ep->remote_seg_id = slot->recv_seg_id;
        ep->conn_step     = UCT_SISCI_EP_CONN_ACCEPTED;
        status            = UCS_OK;
    } else if (state == UCT_SISCI_INBOX_REFUSED) {
        ucs_error("ep %p: node %u refused the connection", ep,
                  ep->remote_node_id);
        ep->conn_step = UCT_SISCI_EP_CONN_REFUSED;
        status        = UCS_ERR_REJECTED;
    } else {
        ucs_error("ep %p: node %u closed the connection before it was set up",
                  ep, ep->remote_node_id);
        uct_sisci_ep_inbox_disconnect(ep);
        return UCS_ERR_CONNECTION_RESET;
    }

    slot->state = UCT_SISCI_INBOX_FREE;
    SCIFlush(NULL, UCT_SISCI_NO_FLAGS);
    uct_sisci_ep_inbox_disconnect(ep);
    return status;
}

/* SISCI callback for this EP's mapping of the peer's receive segment (the AM
 * ring). Only a disconnect matters: the peer is gone and the EP can't be used
 * anymore. Runs on the SISCI callback thread. */
static sci_callback_action_t
uct_sisci_ep_remote_segment_cb(void *arg, sci_remote_segment_t segment,
                               sci_segment_cb_reason_t reason,
                               sci_error_t sci_error)
{
    uct_sisci_ep_t *ep = (uct_sisci_ep_t*)arg;

    if (reason == SCI_CB_DISCONNECT) {
        ep->is_connected = 0;
    }

    return SCI_CALLBACK_CONTINUE;
}

static UCS_CLASS_INIT_FUNC(uct_sisci_ep_t, const uct_ep_params_t *params)
{
    const uct_sisci_iface_addr_t *iface_addr = (const uct_sisci_iface_addr_t*)
                                                       params->iface_addr;
    const uct_sisci_device_addr_t *dev_addr  = (const uct_sisci_device_addr_t*)
                                                       params->dev_addr;
    uct_sisci_iface_t *iface = ucs_derived_of(params->iface, uct_sisci_iface_t);
    ucs_status_t status;
    unsigned int ep_conn_index;

    UCT_EP_PARAMS_CHECK_DEV_IFACE_ADDRS(params);

    self->remote_node_id    = dev_addr->node_id;
    self->super.super.iface = params->iface;
    UCS_CLASS_CALL_SUPER_INIT(uct_base_ep_t, &iface->super);

    ucs_debug("ep %p connecting to node %u interrupt %u", self,
              self->remote_node_id, iface_addr->interrupt_no);

    /* This EP's ack slot in the local iface's ctl segment, written by the
     * peer. No lock needed, since multi-threaded workers are refused at
     * iface init. */
    status = uct_sisci_iface_ctl_slot_get(iface, &ep_conn_index);
    if (status != UCS_OK) {
        ucs_error("iface %p: all %u endpoint slots are in use or closing",
                  iface, iface->max_eps);
        return status;
    }

    self->ep_conn_index   = ep_conn_index;
    self->ep_conn_seq_num = 1;
    ucs_arbiter_group_init(&self->pending_q);

    /* The connection request goes out from progress, see
     * uct_sisci_ep_progress_connect */
    self->remote_interrupt_no = iface_addr->interrupt_no;
    self->remote_inbox_seg_id = iface_addr->inbox_seg_id;
    self->conn_step           = UCT_SISCI_EP_CONN_QUEUED;
    self->conn_status         = UCS_INPROGRESS;
    self->inbox_slot          = NULL;
    self->is_connected        = 1;
    ucs_list_add_tail(&iface->connecting_eps, &self->conn_list);

    return UCS_OK;
}

/* Move this EP's connection setup one step along: send the request, read the
 * answer, then map the receive segment the peer created for it. Returns
 * UCS_INPROGRESS until that's done or has failed. Called from iface progress
 * for the first EP in connecting_eps only: an iface has one slot in each
 * peer's inbox, so one request in flight at a time. */
ucs_status_t uct_sisci_ep_progress_connect(uct_sisci_ep_t *ep)
{
    uct_sisci_iface_t *iface = ucs_derived_of(ep->super.super.iface,
                                              uct_sisci_iface_t);
    const char *busy_reason  = NULL;
    ucs_status_t status;
    sci_error_t sci_error;

    ucs_assertv(ep->conn_status == UCS_INPROGRESS, "ep %p conn_status %s", ep,
                ucs_status_string(ep->conn_status));

    /* One deadline for the whole setup: sending the request, waiting for the
     * answer and mapping the receive segment */
    if (ep->conn_step == UCT_SISCI_EP_CONN_QUEUED) {
        ep->conn_step     = UCT_SISCI_EP_CONN_SENDING;
        ep->conn_deadline = uct_sisci_connect_deadline();
    }

    if (ep->conn_step == UCT_SISCI_EP_CONN_SENDING) {
        status = uct_sisci_ep_send_conn_request(ep, &busy_reason);
        if (status == UCS_OK) {
            return UCS_INPROGRESS;
        } else if (status != UCS_ERR_BUSY) {
            goto out;
        } else if (ucs_get_time() < ep->conn_deadline) {
            return UCS_INPROGRESS;
        }

        ucs_error("ep %p: could not send connection request to node %u for"
                  " %d ms: %s", ep, ep->remote_node_id,
                  UCT_SISCI_CONNECT_TIMEOUT_MS, busy_reason);
        status = UCS_ERR_ENDPOINT_TIMEOUT;
        goto out;
    }

    if (ep->conn_step == UCT_SISCI_EP_CONN_WAITING) {
        status = uct_sisci_ep_read_answer(ep);
        if (status == UCS_INPROGRESS) {
            return UCS_INPROGRESS;
        } else if (status != UCS_OK) {
            goto out;
        }
    }

    /* Map the receive segment the peer created for this EP (AM ring). Only
     * before the deadline: the peer frees a connection that isn't mapped by
     * twice the timeout after answering, see uct_sisci_iface_accept. */
    status = uct_sisci_segment_try_connect(
            iface->vdev_ep, ep->remote_node_id, ep->remote_seg_id, 0,
            iface->packet_size_bytes * iface->packet_queue_len,
            uct_sisci_ep_remote_segment_cb, ep, &ep->remote_segment,
            &ep->remote_seg_map, (volatile void**)&ep->remote_seg_buf,
            &sci_error);
    if (status == UCS_ERR_BUSY) {
        if (ucs_get_time() < ep->conn_deadline) {
            return UCS_INPROGRESS;
        }

        ucs_error("ep %p: could not connect to receive segment %u on node %u"
                  " for %d ms: %s", ep, ep->remote_seg_id, ep->remote_node_id,
                  UCT_SISCI_CONNECT_TIMEOUT_MS, SCIGetErrorString(sci_error));
        status = UCS_ERR_ENDPOINT_TIMEOUT;
        goto out;
    } else if (status != UCS_OK) {
        goto out;
    }

    ucs_debug("ep %p connected to receive segment %u on node %u", ep,
              ep->remote_seg_id, ep->remote_node_id);

    /* Sends queued while connecting can go now */
    ucs_arbiter_group_schedule(&iface->arbiter, &ep->pending_q);

out:
    ucs_list_del(&ep->conn_list);
    ep->conn_status = status;
    return status;
}

/* UCP purges pending requests before destroying an EP, so this shouldn't run */
static ucs_arbiter_cb_result_t
uct_sisci_ep_pending_discard_cb(ucs_arbiter_t *arbiter,
                                ucs_arbiter_group_t *group,
                                ucs_arbiter_elem_t *elem, void *arg)
{
    ucs_warn("ep %p destroyed with a pending request still queued", arg);
    return UCS_ARBITER_CB_RESULT_REMOVE_ELEM;
}

static UCS_CLASS_CLEANUP_FUNC(uct_sisci_ep_t)
{
    uct_sisci_iface_t *iface = ucs_derived_of(self->super.super.iface,
                                              uct_sisci_iface_t);

    ucs_arbiter_group_purge(&iface->arbiter, &self->pending_q,
                            uct_sisci_ep_pending_discard_cb, self);

    if (self->conn_status == UCS_INPROGRESS) {
        ucs_list_del(&self->conn_list);
    }

    if (self->inbox_slot != NULL) {
        uct_sisci_ep_inbox_disconnect(self);
    }

    if (self->conn_status == UCS_OK) {
        self->remote_seg_buf = NULL;
        uct_sisci_segment_disconnect(self->remote_segment,
                                     self->remote_seg_map);
        ucs_debug("ep %p destroyed, receive segment %u on node %u", self,
                  self->remote_seg_id, self->remote_node_id);
    } else {
        ucs_debug("ep %p destroyed before connecting to node %u: %s", self,
                  self->remote_node_id, ucs_status_string(self->conn_status));
    }

    uct_sisci_iface_ctl_slot_put(
            iface, self->ep_conn_index,
            (self->conn_step == UCT_SISCI_EP_CONN_WAITING) ||
                    (self->conn_step == UCT_SISCI_EP_CONN_ACCEPTED));
}

UCS_CLASS_DEFINE(uct_sisci_ep_t, uct_base_ep_t);

UCS_CLASS_DEFINE_NEW_FUNC(uct_sisci_ep_t, uct_ep_t, const uct_ep_params_t*);
UCS_CLASS_DEFINE_DELETE_FUNC(uct_sisci_ep_t, uct_ep_t);

/* Whether AM sends can go yet: they write into the peer's receive segment,
 * which is only mapped once connection setup is done. NO_RESOURCE while
 * connecting, or the setup error if it failed. */
static UCS_F_ALWAYS_INLINE ucs_status_t
uct_sisci_ep_check_conn(const uct_sisci_ep_t *ep)
{
    if (ucs_likely(ep->conn_status == UCS_OK)) {
        return UCS_OK;
    }

    return (ep->conn_status == UCS_INPROGRESS) ? UCS_ERR_NO_RESOURCE :
                                                 ep->conn_status;
}

/*
 * remote_addr in the put/get functions below is a VA in the peer's RMA
 * segment, and rkey is that segment mapped here (uct_sisci_rkey_t). It is
 * turned into a pointer into the local mapping:
 *
 *   seg_offset = remote_addr - rkey->base
 *   local_ptr  = rkey->va + seg_offset
 */

ucs_status_t uct_sisci_ep_put_short(uct_ep_h tl_ep, const void *buffer,
                                    unsigned length, uint64_t remote_addr,
                                    uct_rkey_t rkey)
{
    uct_sisci_rkey_t *sisci_rkey = (uct_sisci_rkey_t*)rkey;
    size_t seg_offset;

    UCT_CHECK_LENGTH(length, 0, UCT_SISCI_MAX_PUT_SHORT, "put_short");

    ucs_assertv(remote_addr >= sisci_rkey->base,
                "remote_addr 0x%" PRIx64 " base 0x%" PRIx64, remote_addr,
                sisci_rkey->base);
    seg_offset = (size_t)(remote_addr - sisci_rkey->base);
    ucs_assertv(seg_offset + length <= UCT_SISCI_RMA_SEG_SIZE,
                "seg_offset %zu length %u", seg_offset, length);

    memcpy(UCS_PTR_BYTE_OFFSET(sisci_rkey->va, seg_offset), buffer, length);
    SCIFlush(NULL, UCT_SISCI_NO_FLAGS);
    UCT_TL_EP_STAT_OP(ucs_derived_of(tl_ep, uct_base_ep_t), PUT, SHORT,
                      length);
    return UCS_OK;
}

ssize_t uct_sisci_ep_put_bcopy(uct_ep_h tl_ep, uct_pack_callback_t pack_cb,
                               void *arg, uint64_t remote_addr, uct_rkey_t rkey)
{
    uct_sisci_rkey_t *sisci_rkey = (uct_sisci_rkey_t*)rkey;
    size_t seg_offset;
    ssize_t length;

    ucs_assertv(remote_addr >= sisci_rkey->base,
                "remote_addr 0x%" PRIx64 " base 0x%" PRIx64, remote_addr,
                sisci_rkey->base);
    seg_offset = (size_t)(remote_addr - sisci_rkey->base);

    length = pack_cb(UCS_PTR_BYTE_OFFSET(sisci_rkey->va, seg_offset), arg);
    ucs_assertv(seg_offset + (size_t)length <= UCT_SISCI_RMA_SEG_SIZE,
                "seg_offset %zu length %zd", seg_offset, length);
    SCIFlush(NULL, UCT_SISCI_NO_FLAGS);
    UCT_TL_EP_STAT_OP(ucs_derived_of(tl_ep, uct_base_ep_t), PUT, BCOPY,
                      length);
    return length;
}

/* Blocking DMA between a local and a remote segment. flags is
 * SCI_FLAG_DMA_READ for get and UCT_SISCI_NO_FLAGS for put. */
static ucs_status_t
uct_sisci_iface_dma_transfer(uct_sisci_iface_t *iface,
                             sci_local_segment_t local_seg, size_t local_offset,
                             sci_remote_segment_t remote_seg,
                             size_t remote_offset, size_t length,
                             unsigned flags)
{
    const char *op = (flags & SCI_FLAG_DMA_READ) ? "get" : "put";
    sci_error_t sci_error;
    sci_dma_queue_state_t dma_state;

    SCIStartDmaTransfer(iface->dma_queue, local_seg, remote_seg, local_offset,
                        length, remote_offset, NULL, NULL, flags, &sci_error);
    if (sci_error != SCI_ERR_OK) {
        ucs_warn("SCIStartDmaTransfer (%s) failed: %s, falling back to PIO", op,
                 SCIGetErrorString(sci_error));
        return UCS_ERR_IO_ERROR;
    }

    /* sci_error only covers the wait call; the transfer result is dma_state */
    dma_state = SCIWaitForDMAQueue(iface->dma_queue, SCI_INFINITE_TIMEOUT,
                                   UCT_SISCI_NO_FLAGS, &sci_error);
    if ((sci_error != SCI_ERR_OK) || (dma_state != SCI_DMAQUEUE_DONE)) {
        ucs_warn("SCIWaitForDMAQueue (%s) failed: %s, state %d, using PIO", op,
                 SCIGetErrorString(sci_error), dma_state);
        return UCS_ERR_IO_ERROR;
    }

    return UCS_OK;
}

ucs_status_t uct_sisci_ep_put_zcopy(uct_ep_h tl_ep, const uct_iov_t *iov,
                                    size_t iovcnt, uint64_t remote_addr,
                                    uct_rkey_t rkey, uct_completion_t *comp)
{
    uct_sisci_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_sisci_iface_t);
    uct_sisci_md_t *md       = ucs_derived_of(iface->super.md, uct_sisci_md_t);
    uct_sisci_rkey_t *sisci_rkey = (uct_sisci_rkey_t*)rkey;
    ucs_iov_iter_t iov_iter;
    size_t seg_offset;
    size_t total_len;
    ptrdiff_t src_offset;
    int src_in_pool;

    ucs_assertv(remote_addr >= sisci_rkey->base,
                "remote_addr 0x%" PRIx64 " base 0x%" PRIx64, remote_addr,
                sisci_rkey->base);
    seg_offset = (size_t)(remote_addr - sisci_rkey->base);

    total_len = uct_iov_total_length(iov, iovcnt);
    ucs_assertv(seg_offset + total_len <= UCT_SISCI_RMA_SEG_SIZE,
                "seg_offset %zu length %zu", seg_offset, total_len);
    UCT_TL_EP_STAT_OP(ucs_derived_of(tl_ep, uct_base_ep_t), PUT, ZCOPY,
                      total_len);

    /* Large put from a buffer in the MD's RMA segment: DMA straight from
     * that segment, with no copy. The range check stays behind the threshold so
     * small puts don't pay it. */
    if ((total_len > UCT_SISCI_PUT_DMA_THRESHOLD) && (iovcnt == 1) &&
        (iov[0].count == 1)) {
        src_offset  = UCS_PTR_BYTE_DIFF(md->rma_buf, iov[0].buffer);
        src_in_pool = (src_offset >= 0) &&
                      ((size_t)src_offset + total_len <=
                       UCT_SISCI_RMA_SEG_SIZE);
        if (src_in_pool &&
            (uct_sisci_iface_dma_transfer(iface, md->rma_seg,
                                          (size_t)src_offset,
                                          sisci_rkey->segment, seg_offset,
                                          total_len,
                                          UCT_SISCI_NO_FLAGS) == UCS_OK)) {
            return UCS_OK;
        }
    }

    ucs_iov_iter_init(&iov_iter);
    uct_iov_to_buffer(iov, iovcnt, &iov_iter,
                      UCS_PTR_BYTE_OFFSET(sisci_rkey->va, seg_offset),
                      total_len);

    SCIFlush(NULL, UCT_SISCI_NO_FLAGS);
    return UCS_OK;
}

/* Return where to read remote_addr from: the DMA staging buffer, or the PIO
 * window if the read is small or DMA fails */
static const void *uct_sisci_ep_read_src(const uct_sisci_rkey_t *sisci_rkey,
                                         uct_sisci_iface_t *iface,
                                         uint64_t remote_addr, size_t length)
{
    size_t seg_offset;

    ucs_assertv(remote_addr >= sisci_rkey->base,
                "remote_addr 0x%" PRIx64 " base 0x%" PRIx64, remote_addr,
                sisci_rkey->base);
    seg_offset = (size_t)(remote_addr - sisci_rkey->base);
    ucs_assertv(seg_offset + length <= UCT_SISCI_RMA_SEG_SIZE,
                "seg_offset %zu length %zu", seg_offset, length);

    if ((length > UCT_SISCI_GET_DMA_THRESHOLD) &&
        (uct_sisci_iface_dma_transfer(iface, iface->dma_segment, 0,
                                      sisci_rkey->segment, seg_offset, length,
                                      SCI_FLAG_DMA_READ) == UCS_OK)) {
        return iface->dma_buffer;
    }

    return (const uint8_t*)sisci_rkey->va + seg_offset;
}

/* Read length bytes at remote_addr into dest */
static void uct_sisci_ep_read(const uct_sisci_rkey_t *sisci_rkey,
                              uct_sisci_iface_t *iface, uint64_t remote_addr,
                              size_t length, void *dest)
{
    uct_sisci_md_t *md    = ucs_derived_of(iface->super.md, uct_sisci_md_t);
    ptrdiff_t dest_offset = UCS_PTR_BYTE_DIFF(md->rma_buf, dest);
    size_t seg_offset;
    int dest_in_pool;

    ucs_assertv(remote_addr >= sisci_rkey->base,
                "remote_addr 0x%" PRIx64 " base 0x%" PRIx64, remote_addr,
                sisci_rkey->base);
    seg_offset = (size_t)(remote_addr - sisci_rkey->base);
    ucs_assertv(seg_offset + length <= UCT_SISCI_RMA_SEG_SIZE,
                "seg_offset %zu length %zu", seg_offset, length);

    dest_in_pool = (dest_offset >= 0) &&
                   ((size_t)dest_offset + length <= UCT_SISCI_RMA_SEG_SIZE);

    /* Small reads: PIO */
    if (length <= UCT_SISCI_GET_DMA_THRESHOLD) {
        memcpy(dest, (const uint8_t*)sisci_rkey->va + seg_offset, length);
        return;
    }

    /* dest is in the MD's RMA segment: DMA straight into it */
    if (dest_in_pool &&
        (uct_sisci_iface_dma_transfer(iface, md->rma_seg, (size_t)dest_offset,
                                      sisci_rkey->segment, seg_offset, length,
                                      SCI_FLAG_DMA_READ) == UCS_OK)) {
        return;
    }

    /* Otherwise, or if that failed: DMA into the staging segment, then copy */
    if (uct_sisci_iface_dma_transfer(iface, iface->dma_segment, 0,
                                     sisci_rkey->segment, seg_offset, length,
                                     SCI_FLAG_DMA_READ) == UCS_OK) {
        memcpy(dest, iface->dma_buffer, length);
        return;
    }

    /* DMA failed: PIO */
    memcpy(dest, (const uint8_t*)sisci_rkey->va + seg_offset, length);
}

ucs_status_t uct_sisci_ep_get_short(uct_ep_h tl_ep, void *buffer,
                                    unsigned length, uint64_t remote_addr,
                                    uct_rkey_t rkey)
{
    uct_sisci_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_sisci_iface_t);

    UCT_CHECK_LENGTH(length, 0, UCT_SISCI_MAX_PUT_SHORT, "get_short");

    uct_sisci_ep_read((uct_sisci_rkey_t*)rkey, iface, remote_addr, length,
                      buffer);
    UCT_TL_EP_STAT_OP(ucs_derived_of(tl_ep, uct_base_ep_t), GET, SHORT,
                      length);
    return UCS_OK;
}

ucs_status_t uct_sisci_ep_get_bcopy(uct_ep_h tl_ep,
                                    uct_unpack_callback_t unpack_cb, void *arg,
                                    size_t length, uint64_t remote_addr,
                                    uct_rkey_t rkey, uct_completion_t *comp)
{
    uct_sisci_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_sisci_iface_t);

    unpack_cb(arg,
              uct_sisci_ep_read_src((uct_sisci_rkey_t*)rkey, iface, remote_addr,
                                     length),
              length);
    UCT_TL_EP_STAT_OP(ucs_derived_of(tl_ep, uct_base_ep_t), GET, BCOPY,
                      length);
    return UCS_OK;
}

ucs_status_t uct_sisci_ep_get_zcopy(uct_ep_h tl_ep, const uct_iov_t *iov,
                                    size_t iovcnt, uint64_t remote_addr,
                                    uct_rkey_t rkey, uct_completion_t *comp)
{
    uct_sisci_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_sisci_iface_t);
    uint64_t addr            = remote_addr;
    size_t i;

    for (i = 0; i < iovcnt; i++) {
        uct_sisci_ep_read((uct_sisci_rkey_t*)rkey, iface, addr, iov[i].length,
                          iov[i].buffer);
        addr += iov[i].length;
    }

    UCT_TL_EP_STAT_OP(ucs_derived_of(tl_ep, uct_base_ep_t), GET, ZCOPY,
                      addr - remote_addr);
    return UCS_OK;
}

/* Send an AM by writing it into the next slot of the AM ring, in the receive
 * segment the peer created for this EP. Slot layout:
 * [ uct_sisci_am_hdr_t | uint64_t header | payload ] */
ucs_status_t uct_sisci_ep_am_short(uct_ep_h tl_ep, uint8_t id, uint64_t header,
                                   const void *payload, unsigned length)
{
    uct_sisci_ep_t *ep       = ucs_derived_of(tl_ep, uct_sisci_ep_t);
    uct_sisci_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_sisci_iface_t);
    uct_sisci_ctl_t *ctl     = &iface->ctls[ep->ep_conn_index];
    uct_sisci_am_hdr_t *am_hdr;
    uint32_t slot_offset;
    uint32_t payload_offset;
    ucs_status_t status;

    status = uct_sisci_ep_check_conn(ep);
    if (ucs_unlikely(status != UCS_OK)) {
        return status;
    }

    /* AM ring full: no free slot until the peer acks one */
    if (ep->ep_conn_seq_num - ctl->ep_conn_ack > iface->packet_queue_len) {
        return UCS_ERR_NO_RESOURCE;
    }

    UCT_CHECK_LENGTH(sizeof(*am_hdr) + sizeof(header) + length, 0,
                     iface->packet_size_bytes, "am_short");
    UCT_CHECK_AM_ID(id);

    slot_offset    = iface->packet_size_bytes *
                     (ep->ep_conn_seq_num % iface->packet_queue_len);
    payload_offset = slot_offset + sizeof(*am_hdr);

    uct_am_short_fill_data((void*)&ep->remote_seg_buf[payload_offset], header,
                           payload, length, UCS_ARCH_MEMCPY_NT_DEST);

    /* Flush so the payload lands before the posted flag */
    am_hdr            = (uct_sisci_am_hdr_t*)&ep->remote_seg_buf[slot_offset];
    am_hdr->am_id     = id;
    am_hdr->am_length = length + sizeof(header);
    SCIFlush(NULL, UCT_SISCI_NO_FLAGS);
    am_hdr->am_message_posted = 1;
    SCIFlush(NULL, UCT_SISCI_NO_FLAGS);

    uct_iface_trace_am(&iface->super, UCT_AM_TRACE_TYPE_SEND, id,
                       (void*)&ep->remote_seg_buf[payload_offset],
                       length + sizeof(header), "TX: AM_SHORT");
    UCT_TL_EP_STAT_OP(&ep->super, AM, SHORT, length + sizeof(header));
    ep->ep_conn_seq_num++;

    return UCS_OK;
}

/* Like am_short, with the payload from an iov. AM ring slot layout:
 * [ uct_sisci_am_hdr_t | iov[0] | iov[1] | ... ] */
ucs_status_t uct_sisci_ep_am_short_iov(uct_ep_h tl_ep, uint8_t id,
                                       const uct_iov_t *iov, size_t iovcnt)
{
    uct_sisci_ep_t *ep       = ucs_derived_of(tl_ep, uct_sisci_ep_t);
    uct_sisci_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_sisci_iface_t);
    uct_sisci_ctl_t *ctl     = &iface->ctls[ep->ep_conn_index];
    uct_sisci_am_hdr_t *am_hdr;
    ucs_iov_iter_t iov_iter;
    uint32_t slot_offset;
    uint32_t payload_offset;
    size_t iov_total_len;
    size_t bytes_copied;
    ucs_status_t status;

    status = uct_sisci_ep_check_conn(ep);
    if (ucs_unlikely(status != UCS_OK)) {
        return status;
    }

    /* AM ring full: no free slot until the peer acks one */
    if (ep->ep_conn_seq_num - ctl->ep_conn_ack > iface->packet_queue_len) {
        return UCS_ERR_NO_RESOURCE;
    }

    iov_total_len = uct_iov_total_length(iov, iovcnt);

    UCT_CHECK_LENGTH(iov_total_len + sizeof(*am_hdr), 0,
                     iface->packet_size_bytes, "am_short_iov");
    UCT_CHECK_AM_ID(id);

    slot_offset    = iface->packet_size_bytes *
                     (ep->ep_conn_seq_num % iface->packet_queue_len);
    payload_offset = slot_offset + sizeof(*am_hdr);

    ucs_iov_iter_init(&iov_iter);
    bytes_copied = uct_iov_to_buffer(iov, iovcnt, &iov_iter,
                                     (void*)&ep->remote_seg_buf[payload_offset],
                                     iov_total_len);
    ucs_assertv(bytes_copied == iov_total_len, "copied %zu of %zu bytes",
                bytes_copied, iov_total_len);

    /* Flush so the payload lands before the posted flag */
    am_hdr            = (uct_sisci_am_hdr_t*)&ep->remote_seg_buf[slot_offset];
    am_hdr->am_id     = id;
    am_hdr->am_length = iov_total_len;
    SCIFlush(NULL, UCT_SISCI_NO_FLAGS);
    am_hdr->am_message_posted = 1;
    SCIFlush(NULL, UCT_SISCI_NO_FLAGS);

    uct_iface_trace_am(&iface->super, UCT_AM_TRACE_TYPE_SEND, id,
                       (void*)&ep->remote_seg_buf[payload_offset],
                       iov_total_len, "TX: AM_SHORT_IOV");
    UCT_TL_EP_STAT_OP(&ep->super, AM, SHORT, iov_total_len);
    ep->ep_conn_seq_num++;

    return UCS_OK;
}

/* Like am_short, with the payload packed by pack_cb. AM ring slot layout:
 * [ uct_sisci_am_hdr_t | packed payload ] */
ssize_t uct_sisci_ep_am_bcopy(uct_ep_h tl_ep, uint8_t id,
                              uct_pack_callback_t pack_cb, void *arg,
                              unsigned flags)
{
    uct_sisci_ep_t *ep       = ucs_derived_of(tl_ep, uct_sisci_ep_t);
    uct_sisci_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_sisci_iface_t);
    uct_sisci_ctl_t *ctl     = &iface->ctls[ep->ep_conn_index];
    uct_sisci_am_hdr_t *am_hdr;
    uint32_t slot_offset;
    uint32_t payload_offset;
    ssize_t length;
    ucs_status_t status;

    status = uct_sisci_ep_check_conn(ep);
    if (ucs_unlikely(status != UCS_OK)) {
        return status;
    }

    /* AM ring full: no free slot until the peer acks one */
    if (ep->ep_conn_seq_num - ctl->ep_conn_ack > iface->packet_queue_len) {
        return UCS_ERR_NO_RESOURCE;
    }

    UCT_CHECK_AM_ID(id);

    slot_offset    = iface->packet_size_bytes *
                     (ep->ep_conn_seq_num % iface->packet_queue_len);
    payload_offset = slot_offset + sizeof(*am_hdr);

    am_hdr = (uct_sisci_am_hdr_t*)&ep->remote_seg_buf[slot_offset];

    length = pack_cb((void*)&ep->remote_seg_buf[payload_offset], arg);

    /* Flush so the payload lands before the posted flag */
    am_hdr->am_id     = id;
    am_hdr->am_length = length;
    SCIFlush(NULL, UCT_SISCI_NO_FLAGS);
    am_hdr->am_message_posted = 1;
    SCIFlush(NULL, UCT_SISCI_NO_FLAGS);

    uct_iface_trace_am(&iface->super, UCT_AM_TRACE_TYPE_SEND, id,
                       (void*)&ep->remote_seg_buf[payload_offset], length,
                       "TX: AM_BCOPY");
    UCT_TL_EP_STAT_OP(&ep->super, AM, BCOPY, length);
    ep->ep_conn_seq_num++;

    return length;
}

/* Like am_short, with a header of any length and the payload from an iov.
 * AM ring slot layout: [ uct_sisci_am_hdr_t | header | iov payload ] */
ucs_status_t uct_sisci_ep_am_zcopy(uct_ep_h uct_ep, uint8_t id,
                                   const void *header, unsigned header_length,
                                   const uct_iov_t *iov, size_t iovcnt,
                                   unsigned flags, uct_completion_t *comp)
{
    uct_sisci_ep_t *ep       = ucs_derived_of(uct_ep, uct_sisci_ep_t);
    uct_sisci_iface_t *iface = ucs_derived_of(uct_ep->iface, uct_sisci_iface_t);
    uct_sisci_ctl_t *ctl     = &iface->ctls[ep->ep_conn_index];
    size_t iov_total_len     = uct_iov_total_length(iov, iovcnt);
    size_t total_size        = sizeof(uct_sisci_am_hdr_t) + header_length +
                               iov_total_len;
    uct_sisci_am_hdr_t *am_hdr;
    uint8_t *dest_hdr;
    void *dest_payload;
    ucs_iov_iter_t iov_iter;
    size_t bytes_copied;
    uint32_t slot_offset;
    ucs_status_t status;

    status = uct_sisci_ep_check_conn(ep);
    if (ucs_unlikely(status != UCS_OK)) {
        return status;
    }

    /* AM ring full: no free slot until the peer acks one */
    if (ep->ep_conn_seq_num - ctl->ep_conn_ack > iface->packet_queue_len) {
        return UCS_ERR_NO_RESOURCE;
    }

    UCT_CHECK_LENGTH(total_size, 0, iface->packet_size_bytes, "am_zcopy");
    UCT_CHECK_AM_ID(id);

    slot_offset = iface->packet_size_bytes *
                  (ep->ep_conn_seq_num % iface->packet_queue_len);

    am_hdr       = (uct_sisci_am_hdr_t*)&ep->remote_seg_buf[slot_offset];
    dest_hdr     = (uint8_t*)&am_hdr[1];
    dest_payload = dest_hdr + header_length;

    am_hdr->am_id     = id;
    am_hdr->am_length = header_length + iov_total_len;

    memcpy(dest_hdr, header, header_length);

    ucs_iov_iter_init(&iov_iter);
    bytes_copied = uct_iov_to_buffer(iov, iovcnt, &iov_iter, dest_payload,
                                     iov_total_len);
    ucs_assertv(bytes_copied == iov_total_len, "copied %zu of %zu bytes",
                bytes_copied, iov_total_len);

    /* Flush so the payload lands before the posted flag */
    SCIFlush(NULL, UCT_SISCI_NO_FLAGS);
    am_hdr->am_message_posted = 1;
    SCIFlush(NULL, UCT_SISCI_NO_FLAGS);

    uct_iface_trace_am(&iface->super, UCT_AM_TRACE_TYPE_SEND, id, dest_hdr,
                       header_length + iov_total_len, "TX: AM_ZCOPY");
    UCT_TL_EP_STAT_OP(&ep->super, AM, ZCOPY, header_length + iov_total_len);
    ep->ep_conn_seq_num++;

    return UCS_OK;
}

typedef struct {
    uct_pending_purge_callback_t cb;
    void                         *arg;
} uct_sisci_pending_purge_args_t;

static ucs_arbiter_cb_result_t
uct_sisci_ep_pending_purge_cb(ucs_arbiter_t *arbiter,
                              ucs_arbiter_group_t *group,
                              ucs_arbiter_elem_t *elem, void *arg)
{
    uct_sisci_pending_purge_args_t *args = arg;
    uct_pending_req_t *req = ucs_container_of(elem, uct_pending_req_t, priv);

    if (args->cb != NULL) {
        args->cb(req, args->arg);
    }

    return UCS_ARBITER_CB_RESULT_REMOVE_ELEM;
}

ucs_status_t
uct_sisci_ep_pending_add(uct_ep_h tl_ep, uct_pending_req_t *req, unsigned flags)
{
    uct_sisci_ep_t *ep       = ucs_derived_of(tl_ep, uct_sisci_ep_t);
    uct_sisci_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_sisci_iface_t);
    uct_sisci_ctl_t *ctl     = &iface->ctls[ep->ep_conn_index];

    /* Failed EP: the caller retries and gets the error from the send */
    if (UCS_STATUS_IS_ERR(ep->conn_status)) {
        return UCS_ERR_BUSY;
    }

    /* Connected, room in the window and nothing queued ahead: the caller
     * retries */
    if ((ep->conn_status == UCS_OK) &&
        ucs_arbiter_group_is_empty(&ep->pending_q) &&
        (ep->ep_conn_seq_num - ctl->ep_conn_ack <= iface->packet_queue_len)) {
        return UCS_ERR_BUSY;
    }

    uct_pending_req_arb_group_push(&ep->pending_q, req);
    UCT_TL_EP_STAT_PEND(&ep->super);

    /* While connecting, uct_sisci_ep_progress_connect schedules the group */
    if (ep->conn_status == UCS_OK) {
        ucs_arbiter_group_schedule(&iface->arbiter, &ep->pending_q);
    }

    return UCS_OK;
}

void uct_sisci_ep_pending_purge(uct_ep_h tl_ep, uct_pending_purge_callback_t cb,
                                void *arg)
{
    uct_sisci_ep_t *ep       = ucs_derived_of(tl_ep, uct_sisci_ep_t);
    uct_sisci_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_sisci_iface_t);
    uct_sisci_pending_purge_args_t args = {
        .cb  = cb,
        .arg = arg
    };

    ucs_arbiter_group_purge(&iface->arbiter, &ep->pending_q,
                            uct_sisci_ep_pending_purge_cb, &args);
}

ucs_status_t uct_sisci_ep_flush(uct_ep_h tl_ep, unsigned flags,
                               uct_completion_t *comp)
{
    uct_sisci_ep_t *ep       = ucs_derived_of(tl_ep, uct_sisci_ep_t);
    uct_sisci_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_sisci_iface_t);
    uct_sisci_ctl_t *ctl     = &iface->ctls[ep->ep_conn_index];
    ucs_status_t status;

    /* Sends are done when they return. With the ring full, sends go to
     * pending and the flush is queued behind them. */
    if (!(flags & UCT_FLUSH_FLAG_CANCEL)) {
        status = uct_sisci_ep_check_conn(ep);
        if (status != UCS_OK) {
            return status;
        }

        if (ep->ep_conn_seq_num - ctl->ep_conn_ack > iface->packet_queue_len) {
            return UCS_ERR_NO_RESOURCE;
        }
    }

    return uct_base_ep_flush(tl_ep, flags, comp);
}
