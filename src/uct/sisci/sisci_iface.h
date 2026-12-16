/*
 * Copyright (C) Dolphin Interconnect Solutions AS, 2025-2026. ALL RIGHTS RESERVED.
 * See file LICENSE for terms.
 */

#ifndef UCT_SISCI_IFACE_H
#define UCT_SISCI_IFACE_H

#include <uct/base/uct_iface.h>
#include <ucs/datastruct/arbiter.h>
#include <ucs/datastruct/list.h>
#include <ucs/type/spinlock.h>

#include <sisci_error.h>
#include <sisci_api.h>

#define UCT_SISCI_NAME "sisci"

#define UCT_SISCI_LOCAL_ADAPTER_NO 0
#define UCT_SISCI_NO_FLAGS         0
/* Most connections per iface in each direction: outgoing EPs (one ctl slot
 * each) and incoming connections (one connection descriptor each, sci_cds[]).
 * The MAX_NUM_EPS and MAX_EPS config defaults must match. */
#define UCT_SISCI_MAX_EPS 32

/* Maximum bytes for put_short. put_short and put_bcopy both copy into the
 * PIO window, so this limit only decides where the caller switches from one
 * to the other. */
#define UCT_SISCI_MAX_PUT_SHORT 4096

/* Size of the MD's RMA segment and of the iface's DMA staging segment. Needs
 * the driver's ntb_memory_preallocation_size_mb raised above its default. */
#define UCT_SISCI_RMA_SEG_SIZE (16 * 1024 * 1024)

/* get above this size uses DMA instead of PIO reads */
#define UCT_SISCI_GET_DMA_THRESHOLD 255

/* put_zcopy above this size uses DMA, if the source is in the MD's RMA
 * segment. PIO writes are posted, so DMA only wins for large transfers. */
#define UCT_SISCI_PUT_DMA_THRESHOLD (512 * 1024)

/* DMA queue length. Transfers are waited for before the op returns. */
#define UCT_SISCI_DMA_QUEUE_MAX_ENTRIES 10

/* Maximum iov count for active messages */
#define UCT_SISCI_AM_MAX_IOV 10

/* How long connection setup retries a SISCI connect, or waits for the peer's
 * answer, before giving up */
#define UCT_SISCI_CONNECT_TIMEOUT_MS 10000

/* Most sisci ifaces that can be open on one node at a time, across all
 * processes. Every iface's inbox (where peers write connection requests) has a
 * slot for each iface on every node, so iface open fails past this. */
#define UCT_SISCI_MAX_IFACES_PER_NODE 16

/* Size of an iface's inbox: a slot for every iface on every node. SISCI node
 * IDs are multiples of 4 below 256, so 64 nodes. */
#define UCT_SISCI_INBOX_NODES 64
#define UCT_SISCI_INBOX_SLOTS \
    (UCT_SISCI_INBOX_NODES * UCT_SISCI_MAX_IFACES_PER_NODE)

/* Segments get IDs from [UCT_SISCI_AUTO_SEG_ID_START, +128] with
 * SCI_FLAG_AUTO_ID. Inbox segments take fixed IDs from
 * UCT_SISCI_INBOX_SEG_ID_BASE, outside that range. The offset from the base
 * is the iface's index on its node. */
#define UCT_SISCI_AUTO_SEG_ID_START 1024
#define UCT_SISCI_INBOX_SEG_ID_BASE 2048

/* Iface address exchanged before EP creation. Where put and get go is in the
 * rkey, see uct_sisci_packed_rkey_t. */
typedef struct {
    unsigned int interrupt_no; /* Triggered after writing a request */
    unsigned int inbox_seg_id; /* Where connection requests are written */
} UCS_S_PACKED uct_sisci_iface_addr_t;

typedef struct {
    unsigned int node_id;
} UCS_S_PACKED uct_sisci_device_addr_t;

/* Connection state in an EP's ctl slot, written by the peer */
typedef enum {
    UCT_SISCI_CONN_NONE,  /* The peer may still write the slot */
    UCT_SISCI_CONN_CLOSED /* The peer has closed its side and won't write the
                          * slot again */
} uct_sisci_conn_state_t;

/* An EP's ctl slot: its entry in its iface's control segment. The peer that
 * accepted the EP's connection writes acks into it for the packets it has
 * taken off the AM ring, and CLOSED when it's done. */
typedef struct {
    volatile uint64_t ep_conn_ack; /* Packets the peer has taken so far */
    volatile uint32_t conn_state; /* uct_sisci_conn_state_t */
} uct_sisci_ctl_t;

/* Who owns a slot in the iface's control segment */
typedef enum {
    UCT_SISCI_CTL_SLOT_FREE,
    UCT_SISCI_CTL_SLOT_IN_USE, /* By an EP */
    UCT_SISCI_CTL_SLOT_CLOSING /* EP destroyed. The peer may still write the
                               * slot until it's CLOSED. */
} uct_sisci_ctl_slot_state_t;

/* Header at the start of every AM ring slot. The sender sets
 * am_message_posted last; the receiver clears it once the AM is handled. */
typedef struct {
    uint8_t          am_id;
    volatile uint8_t am_message_posted;
    unsigned         am_length;
} UCS_S_PACKED uct_sisci_am_hdr_t;

typedef enum {
    UCT_SISCI_CD_AVAILABLE, /* Free */
    UCT_SISCI_CD_RESERVED,  /* Being set up or torn down. Progress skips it. */
    UCT_SISCI_CD_READY,     /* Set up. Progress drains its AM ring. */
} uct_sisci_conn_desc_status_t;

/* A connection descriptor: this iface's side of a connection from a peer EP.
 * It owns the receive segment (the AM ring the EP writes packets into) and
 * maps the EP's ctl slot to send acks back. */
typedef struct {
    volatile uct_sisci_conn_desc_status_t cd_status;
    /* Packets taken off the ring so far. Copied into the EP's ctl slot. */
    uint64_t                    ep_conn_last_ack;

    /* Whether the EP has mapped recv_segment, and whether it has unmapped it
     * again or its node is gone. Set by uct_sisci_iface_recv_segment_cb on the
     * SISCI callback thread; progress closes the connection on peer_gone. */
    volatile int                peer_connected;
    volatile int                peer_gone;
    /* Close the connection if the EP hasn't mapped recv_segment by then */
    ucs_time_t                  connect_deadline;

    sci_local_segment_t         recv_segment;
    sci_map_t                   recv_segment_map;
    unsigned int                recv_segment_id;

    /* Mapped base of recv_segment (the ring buffer the remote EP writes to) */
    uint8_t                     *packet_queue_buf;

    /* Peer EP's ack slot in its iface's control segment */
    uint32_t                    ctl_segment_id;
    sci_remote_segment_t        ctl_segment;
    sci_map_t                   ctl_segment_map;
    uct_sisci_ctl_t              *ctl_buf;
} uct_sisci_conn_desc_t;

/* A connection request: where the requesting EP's ctl slot is, so the peer
 * can map it and write acks into it */
typedef struct {
    int node_id;
    int ctl_segment_id;
    int ep_conn_index;
} uct_sisci_conn_req_t;

/* State of an inbox slot. The initiator writes REQUESTED and FREE; the peer
 * writes the answer. */
typedef enum {
    UCT_SISCI_INBOX_FREE,
    UCT_SISCI_INBOX_REQUESTED,
    UCT_SISCI_INBOX_ACCEPTED, /* recv_seg_id is valid */
    UCT_SISCI_INBOX_REFUSED
} uct_sisci_inbox_state_t;

/* One slot in an iface's inbox. The inbox is a segment each iface makes
 * available so peers can ask it for a connection, with a slot for every iface
 * on every node. The requesting iface writes the request, then REQUESTED, and
 * triggers the receiving iface's interrupt. The receiving iface answers in the
 * same slot, in its own memory, and the requesting iface reads the answer
 * remotely and sets the slot FREE again. */
typedef struct {
    uct_sisci_conn_req_t request;
    volatile uint32_t   recv_seg_id; /* Written before ACCEPTED */
    volatile uint32_t   state; /* uct_sisci_inbox_state_t */
} uct_sisci_inbox_slot_t;

typedef struct {
    uct_iface_config_t super;
    /* AM slot size in bytes, which sets the largest AM that fits */
    size_t             packet_size_bytes;
    /* Number of AM slots per connection */
    unsigned int       packet_queue_len;
    /* Maximum number of endpoints supported by the iface */
    unsigned int       max_eps;
} uct_sisci_iface_config_t;

typedef struct {
    uct_base_iface_t           super;

    /* Local SISCI node ID, obtained from SCIGetLocalNodeId at init time. */
    unsigned int               device_addr;

    /* Per-slot byte size for the AM ring buffer. Each AM send occupies one
     * slot; the slot holds a uct_sisci_am_hdr_t followed by the payload. */
    size_t                     packet_size_bytes;
    /* Number of ring-buffer slots per endpoint connection. */
    uint32_t                   packet_queue_len;
    /* Maximum number of simultaneously connected endpoints. */
    unsigned int               max_eps;

    /* DMA for get and put_zcopy. Transfers finish before the op returns, so
     * at most one is queued. */
    sci_dma_queue_t            dma_queue;
    sci_local_segment_t        dma_segment;
    sci_map_t                  dma_map;
    void                       *dma_buffer;

    /* Connection descriptors: this iface's side of each incoming connection */
    uct_sisci_conn_desc_t       sci_cds[UCT_SISCI_MAX_EPS];

    /* Interrupt peers trigger after writing a connection request into the
     * inbox. Its number is published in iface_addr. */
    sci_local_interrupt_t      interrupt;
    unsigned int               interrupt_no;

    /* This iface's inbox, where peers write connection requests and read the
     * answers, see uct_sisci_inbox_slot_t. Its ID is published in
     * iface_addr. */
    sci_local_segment_t        inbox_segment;
    sci_map_t                  inbox_map;
    unsigned int               inbox_seg_id;
    uct_sisci_inbox_slot_t      *inbox;
    /* This iface's index on its node (inbox_seg_id -
     * UCT_SISCI_INBOX_SEG_ID_BASE). Picks this iface's slot in peers'
     * inboxes. */
    unsigned int               local_index;

    /* A SISCI descriptor holds at most 32 resources of a type, so each
     * segment role gets its own to allow 32 EPs */
    /* Receive segments this iface creates for incoming connections */
    sci_desc_t                 vdev_recv;
    /* EPs' mappings of the receive segments peers create for them */
    sci_desc_t                 vdev_ep;
    /* Connection descriptors' mappings of peer EPs' ctl slots */
    sci_desc_t                 vdev_ctl;
    /* Peer inbox slot and interrupt used while sending a connection request */
    sci_desc_t                 vdev_setup;

    /* Protects sci_cds slot allocation: the connection handler on the SISCI
     * callback thread reserves; progress releases. */
    ucs_spinlock_t             lock;

    /* Pending sends, retried from progress */
    ucs_arbiter_t              arbiter;

    /* EPs whose connection isn't set up yet, oldest first. Progress moves
     * the first one along, see uct_sisci_ep_progress_connect. */
    ucs_list_link_t            connecting_eps;

    /* This iface's record of each ctl slot in ctls: free, used by an EP, or
     * closing. A CLOSING slot is freed once the peer has written CLOSED into
     * it, see uct_sisci_iface_ctl_slot_get. */
    uct_sisci_ctl_slot_state_t  ctl_slot_state[UCT_SISCI_MAX_EPS];

    /* Control segment: a local segment with one uct_sisci_ctl_t slot per
     * local EP. The peer iface that accepted the EP maps the slot and writes
     * acknowledgement counters into it; the EP reads them. */
    unsigned int               ctl_segment_id;
    sci_local_segment_t        ctl_segment;
    sci_map_t                  ctl_segment_map;
    uct_sisci_ctl_t             *ctls;
} uct_sisci_iface_t;


ucs_status_t
uct_sisci_iface_ctl_slot_get(uct_sisci_iface_t *iface, unsigned int *index_p);

void uct_sisci_iface_ctl_slot_put(uct_sisci_iface_t *iface, unsigned int index,
                                  int peer_may_write);

void uct_sisci_iface_ctl_slot_refused(uct_sisci_iface_t *iface,
                                      const uct_sisci_conn_req_t *request);

#endif
