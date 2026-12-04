#include "../../network_stack_driver.h"

#include "../../ptp_defs.h"
#include "../../task_ptp.h"

#include "lwip/err.h"
#include "lwip/igmp.h"
#include "lwip/ip4_addr.h"
#include "lwip/ip_addr.h"
#include "lwip/netif.h"
#include "lwip/udp.h"
#include "netif/ethernet.h"

#include <string.h>

// initialize connection blocks to invalid states
static struct udp_pcb *PTP_L4_PRIMARY_EVENT = NULL;
static struct udp_pcb *PTP_L4_PRIMARY_GENERAL = NULL;
static struct udp_pcb *PTP_L4_PDELAY_EVENT = NULL;
static struct udp_pcb *PTP_L4_PDELAY_GENERAL = NULL;

// store current settings
static PtpTransportType TP = -1;
static PtpDelayMechanism DM = -1;
static bool custom_p2p_8023_primary_dest_valid = false;
static uint8_t custom_p2p_8023_primary_dest[6] = {};
static bool custom_p2p_8023_pdel_dest_valid = false;
static uint8_t custom_p2p_8023_pdel_dest[6] = {};

static const uint8_t zero_mac[6] = {};

static void ptp_transmit_cb(uint32_t ts_s, uint32_t ts_ns, void *tag);
static void ptp_receive_cb(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port);

void ptp_nsd_igmp_join_leave(bool join) {
    // only join IGMP if Transport Type is IP
    if (TP == PTP_TP_IPv4) {
        err_t (*igmp_fn)(const ip_addr_t *, const ip_addr_t *) = join ? igmp_joingroup : igmp_leavegroup; // join or leave

        igmp_fn(&netif_default->ip_addr, &PTP_IGMP_PRIMARY); // join E2E DM message group

        if (DM == PTP_DM_P2P) {
            igmp_fn(&netif_default->ip_addr, &PTP_IGMP_PEER_DELAY); // join P2P DM message group
        }
    }
}

void ptp_nsd_init(const NsdInitSettings * init) {
    // lock LWIP core
    LOCK_TCPIP_CORE();

    // leave current IGMP group if applicable
    ptp_nsd_igmp_join_leave(false);

    // first, close all open connection blocks (zero CBDs won't cause trouble)
    if (PTP_L4_PRIMARY_EVENT != NULL) {
        udp_disconnect(PTP_L4_PRIMARY_EVENT);
        udp_remove(PTP_L4_PRIMARY_EVENT);
        PTP_L4_PRIMARY_EVENT = NULL;
    }
    if (PTP_L4_PRIMARY_GENERAL != NULL) {
        udp_disconnect(PTP_L4_PRIMARY_GENERAL);
        udp_remove(PTP_L4_PRIMARY_GENERAL);
        PTP_L4_PRIMARY_GENERAL = NULL;
    }
    if (PTP_L4_PDELAY_EVENT != NULL) {
        udp_disconnect(PTP_L4_PDELAY_EVENT);
        udp_remove(PTP_L4_PDELAY_EVENT);
        PTP_L4_PDELAY_EVENT = NULL;
    }
    if (PTP_L4_PDELAY_GENERAL != NULL) {
        udp_disconnect(PTP_L4_PDELAY_GENERAL);
        udp_remove(PTP_L4_PDELAY_GENERAL);
        PTP_L4_PDELAY_GENERAL = NULL;
    }

    // calling either parameter with -1 just closes connections
    //
    // Compared as the ENUM's -1, not the int's. unreg_task_ptp() passes {-1, -1}, which is
    // stored into PtpTransportType/PtpDelayMechanism fields; both enums are non-negative, so on a
    // short-enum ABI -- arm-none-eabi GCC's default -- they are unsigned bytes, the -1 is stored
    // as 255, and `init->tp == -1` is always false. GCC then deletes this branch outright and a
    // shutdown request falls through as a "transport 255" reconfiguration instead. Casting the
    // constant to the field's type makes the comparison mean the same thing on every ABI.
    if ((init->tp == (PtpTransportType)-1) || (init->dm == (PtpDelayMechanism)-1)) {
        // message transmission and reception is turned off
        TP = -1;
        DM = -1;

        // Release the core lock taken above. This early return used to leave it held: with
        // LWIP_TCPIP_CORE_LOCKING the core mutex then stays owned by a thread that has moved on,
        // and the whole stack stops, not just PTP -- ARP, ICMP and every other UDP/TCP user block
        // on the next LOCK_TCPIP_CORE() for ever. Wherever the branch above is live (int-sized
        // enums, or short ones once the comparison is fixed), unreg_task_ptp() comes through here.
        UNLOCK_TCPIP_CORE();
        return;
    }

    // open only the necessary ones
    if (init->tp == PTP_TP_IPv4) {
        // open event and general PRIMARY connections
        PTP_L4_PRIMARY_EVENT = udp_new();
        udp_bind(PTP_L4_PRIMARY_EVENT, &PTP_IGMP_PRIMARY, PTP_PORT_EVENT);
        udp_recv(PTP_L4_PRIMARY_EVENT, ptp_receive_cb, NULL);

        PTP_L4_PRIMARY_GENERAL = udp_new();
        udp_bind(PTP_L4_PRIMARY_GENERAL, &PTP_IGMP_PRIMARY, PTP_PORT_GENERAL);
        udp_recv(PTP_L4_PRIMARY_GENERAL, ptp_receive_cb, NULL);

        /* Open event and general PDELAY* connections.
         *
         * These are RECEIVE-only. Transmit below always uses the PRIMARY pair and overrides
         * the destination per message type with udp_sendto(), which is correct: both pairs
         * bind the same local ports, so the pcb a datagram leaves through does not change
         * anything on the wire. Selecting the PDelay pair for transmit instead would change
         * only which pcb the source binding comes from -- so do not "fix" the selection
         * below to match; there is nothing there to fix. */
        if (init->dm == PTP_DM_P2P) {
            PTP_L4_PDELAY_EVENT = udp_new();
            udp_bind(PTP_L4_PDELAY_EVENT, &PTP_IGMP_PEER_DELAY, PTP_PORT_EVENT);
            udp_recv(PTP_L4_PDELAY_EVENT, ptp_receive_cb, NULL);

            PTP_L4_PDELAY_GENERAL = udp_new();
            udp_bind(PTP_L4_PDELAY_GENERAL, &PTP_IGMP_PEER_DELAY, PTP_PORT_GENERAL);
            udp_recv(PTP_L4_PDELAY_GENERAL, ptp_receive_cb, NULL);
        }
    }

    /* Custom P2P 802.3 destinations, RECOMPUTED rather than latched.
     *
     * An all-zero field means "use the standard address", and it is expressed by the absence
     * of an override -- so a profile that supplies none has to take the previous profile's
     * override out of effect. ptp_nsd_init() runs on every profile change, and flags that are
     * only ever set to true made the switch one-way: gPTP, which supplies 01:80:C2:00:00:0E,
     * followed by any other preset, left the node still transmitting to 01:80:C2:00:00:0E
     * while reporting the new profile. */
    const uint8_t mac_size = sizeof(zero_mac);

    custom_p2p_8023_primary_dest_valid =
        (memcmp(init->primary_p2p_8023_dest, zero_mac, mac_size) != 0);
    if (custom_p2p_8023_primary_dest_valid) {
        memcpy(custom_p2p_8023_primary_dest, init->primary_p2p_8023_dest, mac_size);
    }

    custom_p2p_8023_pdel_dest_valid =
        (memcmp(init->pdelay_p2p_8023_dest, zero_mac, mac_size) != 0);
    if (custom_p2p_8023_pdel_dest_valid) {
        memcpy(custom_p2p_8023_pdel_dest, init->pdelay_p2p_8023_dest, mac_size);
    }

    // store configuration
    TP = init->tp;
    DM = init->dm;

    // join new IGMP group
    ptp_nsd_igmp_join_leave(true);

    // unlock LWIP core
    UNLOCK_TCPIP_CORE();
}

/* Enqueue `len` bytes of `p` starting at `offset`, whether or not they are contiguous.
 *
 * p->len is the length of the FIRST pbuf of a chain only; the message is p->tot_len. Both receive
 * paths used to pass p->len, so a message split across a chain reached flexPTP truncated -- and
 * looking complete. That needs a port whose receive buffers are smaller than a PTP frame (a small
 * PBUF_POOL_BUFSIZE, or a driver that chains small DMA buffers), which is uncommon, but nothing
 * here may assume it. The contiguous case, which is nearly every frame, is unchanged; a chain is
 * copied into a MAX_PTP_MSG_SIZE buffer, which is all ptp_receive_enqueue() keeps anyway. */
static void ptp_enqueue_pbuf(struct pbuf *p, uint16_t offset, uint16_t len, PtpTransportType tp) {
    if ((uint32_t)offset + len <= p->len) {
        ptp_receive_enqueue(((uint8_t *)p->payload) + offset, len, p->time_s, p->time_ns, tp);
    } else {
        uint8_t msg[MAX_PTP_MSG_SIZE];
        uint16_t copied = pbuf_copy_partial(p, msg, LWIP_MIN(len, (uint16_t)sizeof(msg)), offset);
        ptp_receive_enqueue(msg, copied, p->time_s, p->time_ns, tp);
    }
}

static void ptp_receive_cb(void *pArg, struct udp_pcb *pPCB, struct pbuf *pP, const ip_addr_t *pAddr, uint16_t port) {
    // put msg into the queue
    ptp_enqueue_pbuf(pP, 0, pP->tot_len, PTP_TP_IPv4);

    // release pbuf resources
    pbuf_free(pP);
}

static void ptp_transmit_cb(uint32_t ts_s, uint32_t ts_ns, void *tag) {
    ptp_transmit_timestamp_cb((uint32_t)tag, ts_s, ts_ns);
}

void ptp_nsd_transmit_msg(RawPtpMessage *pMsg, uint32_t uid) {
    if (pMsg == NULL) {
        MSG("NULL!!!\n");
        return;
    }

    PtpMessageClass mc = pMsg->tx_mc;
    PtpMessageType mt = pMsg->tx_mt;

    // allocate buffer
    struct pbuf *p = NULL;
    p = pbuf_alloc((TP == PTP_TP_IPv4) ? PBUF_TRANSPORT : PBUF_LINK, pMsg->size, PBUF_RAM);

    /* pbuf_alloc() returns NULL when lwIP's heap is exhausted, which sustained receive pressure
     * will do. Dereferencing it here faulted the board rather than dropping a message -- and a
     * transmit that cannot get memory is exactly the case where dropping is right. */
    if (p == NULL) {
        return;
    }

    // fill buffer
    memcpy(p->payload, pMsg->data, pMsg->size);

    // set transmit callback
    p->tag = (void *)uid;
    p->tx_cb = ptp_transmit_cb;

    // lock LWIP core
    LOCK_TCPIP_CORE();

    // is it a Peer Delay Mechanism related message?
    bool isPDel_ = (mt == PTP_MT_PDelay_Req) || (mt == PTP_MT_PDelay_Resp) || (mt == PTP_MT_PDelay_Resp_Follow_Up);

    // narrow down by transport type
    if (TP == PTP_TP_IPv4) {
        // Always the PRIMARY pair: the destination, not the pcb, is what selects the group.
        // See the note on the PDELAY* pcbs in ptp_nsd_init().
        struct udp_pcb *conn = (mc == PTP_MC_EVENT) ? PTP_L4_PRIMARY_EVENT : PTP_L4_PRIMARY_GENERAL; // select connection by message type
        uint16_t port = (mc == PTP_MC_EVENT) ? PTP_PORT_EVENT : PTP_PORT_GENERAL;    // select port by message class
        ip_addr_t ipaddr = isPDel_ ? PTP_IGMP_PEER_DELAY : PTP_IGMP_PRIMARY;         // select destination IP-address by PDel*/primary message types
        udp_sendto(conn, p, &ipaddr, port);                                          // send packet
    } else if (TP == PTP_TP_802_3) {
        const uint8_t *ethaddr = isPDel_ ? 
            (custom_p2p_8023_pdel_dest_valid ? custom_p2p_8023_pdel_dest : PTP_ETHERNET_PEER_DELAY) : 
            (custom_p2p_8023_primary_dest_valid ? custom_p2p_8023_primary_dest : PTP_ETHERNET_PRIMARY); // select destination address by PDel*/primary message types
        ethernet_output(netif_default, p, (struct eth_addr *)netif_default->hwaddr, (struct eth_addr *)ethaddr, ETHERTYPE_PTP);
    }

    // unlock LWIP core
    UNLOCK_TCPIP_CORE();

    /* Untag the pbuf before releasing it.
     *
     * tx_cb and tag live in LWIP_PBUF_CUSTOM_DATA, which lwIP does not initialise on
     * allocation -- it manages its own fields and nothing else. So whatever is left here
     * survives into the next allocation that lands on this memory, and a port that gates
     * hardware transmit timestamping on `p->tx_cb != NULL`, which is the only signal this
     * driver offers, then requests a timestamp for a frame that never asked for one and
     * reports it against a stale uid.
     *
     * The send above is synchronous -- udp_sendto() and ethernet_output() reach
     * netif->linkoutput before returning -- so the driver has already taken both values. */
    p->tx_cb = NULL;
    p->tag = NULL;

    pbuf_free(p); // release buffer
}

void ptp_transmit_free(struct pbuf *pPBuf) {
    pbuf_free(pPBuf);
}

void ptp_nsd_get_interface_address(uint8_t *hwa) {
    memcpy(hwa, netif_default->hwaddr, netif_default->hwaddr_len);
}

#define ETHERNET_HEADER_LENGTH (14)

// hook for L2 PTP messages
err_t hook_unknown_ethertype(struct pbuf *pbuf, struct netif *netif) {
    // aquire ethertype
    uint16_t etherType = 0;
    memcpy(&etherType, ((uint8_t *)pbuf->payload) + 12, 2);
    etherType = FLEXPTP_ntohs(etherType);
    if (etherType == ETHERTYPE_PTP) {
        // verify Ethernet address
    	const uint8_t *pdel_des_ethaddr = (custom_p2p_8023_pdel_dest_valid ? custom_p2p_8023_pdel_dest : PTP_ETHERNET_PEER_DELAY);
    	const uint8_t *primary_dest_ethaddr = (custom_p2p_8023_primary_dest_valid ? custom_p2p_8023_primary_dest : PTP_ETHERNET_PRIMARY);
        if (!memcmp(primary_dest_ethaddr, pbuf->payload, 6) || !memcmp(pdel_des_ethaddr, pbuf->payload, 6)) { //
            // ethernet_input() has already rejected frames of ETHERNET_HEADER_LENGTH or less, so
            // the subtraction cannot underflow; tot_len, not len, because the frame may be chained.
            ptp_enqueue_pbuf(pbuf, ETHERNET_HEADER_LENGTH, pbuf->tot_len - ETHERNET_HEADER_LENGTH, PTP_TP_802_3);
        }
    }

    pbuf_free(pbuf);

    return ERR_OK;
}
