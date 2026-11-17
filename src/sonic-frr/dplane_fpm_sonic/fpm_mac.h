// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The FPM MAC (AF_BRIDGE neighbour) messages exchanged with fpmsyncd: decoding
 * the local MACs SONiC sends, encoding the remote MACs and MAC pins FRR sends.
 * Also the encoding of the EVPN FDB nexthops FRR sends.
 *
 * Kept free of zebra state so both directions can be unit tested on their own,
 * and so the decode runs on the FPM thread while the caller applies the result
 * on zebra's main thread.
 */
#ifndef _FPM_MAC_H
#define _FPM_MAC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <linux/rtnetlink.h>

#ifndef ETH_ALEN
#define ETH_ALEN 6
#endif

/* Present only on newer kernel headers. */
#ifndef NTF_STICKY
#define NTF_STICKY 0x40
#endif

struct fpm_hw_mac {
	int ifindex;		/* bridge port the hardware learnt the MAC on */
	uint8_t mac[ETH_ALEN];
	uint16_t vid;		/* VLAN on that port, 0 when untagged */
	uint32_t generation;	/* fpmsyncd session that sent it (nlmsg_seq) */
	bool del;		/* aged out, or no longer on the port */
	bool sticky;		/* static MAC: EVPN sticky, it may not move */
	bool set_static;	/* zebra wrote the entry static; its writes only */
	bool learnt;		/* this module wrote it, DPLANE_MAC_LEARNT; writes only */
};

/*
 * Decode the AF_BRIDGE RTM_NEWNEIGH/RTM_DELNEIGH that fpmsyncd sends for each
 * entry fdborch writes to or removes from STATE_DB FDB_TABLE. Returns false and
 * leaves *out untouched when the message is not a usable local MAC.
 *
 * fpmsyncd follows zebra's own FDB encoding (netlink_macfdb_update_ctx()):
 *
 *   field        dynamic MAC                   static MAC
 *   ndm_ifindex  bridge port                   bridge port
 *   ndm_flags    NTF_MASTER | NTF_EXT_LEARNED  NTF_MASTER | NTF_EXT_LEARNED |
 *                                              NTF_STICKY
 *   ndm_state    NUD_REACHABLE                 NUD_REACHABLE | NUD_NOARP
 *   NDA_LLADDR   MAC                           MAC
 *   NDA_VLAN     VLAN                          VLAN
 *
 * NTF_STICKY is the EVPN sticky bit: the MAC may not move. NUD_NOARP only means
 * the entry does not age.
 */
extern bool fpm_mac_decode(const struct nlmsghdr *hdr, struct fpm_hw_mac *out);

/*
 * A MAC is stale when the FPM learnt it and the replay that just ended did not
 * refresh it. Every message fpmsyncd sends carries the current generation, not
 * only the replayed ones, so a refresh arriving while the sweep is held saves
 * the MAC by stamping it. Anything zebra learnt by other means is not ours to
 * remove.
 */
extern bool fpm_mac_is_stale(bool fpm_learned, uint32_t mac_generation,
			     uint32_t sweep_generation);

/* An Ethernet Segment cannot have more VTEPs than this; matches zebra's own
 * ES_VTEP_MAX_CNT, repeated here to keep this module free of zebra headers. */
#define FPM_FDB_NH_MAX_MEMBERS 10

/*
 * One EVPN FDB nexthop: either a single remote VTEP (family AF_INET/AF_INET6
 * with addr set) or a group naming other FDB nexthop ids (family AF_UNSPEC with
 * members set). A delete carries neither.
 */
struct fpm_fdb_nh {
	uint32_t id;
	uint8_t family;
	uint8_t addr[16];
	uint32_t member_cnt;
	const uint32_t *members;
	bool del;
};

/*
 * Encode into buf the message zebra would have given the kernel, so the
 * receiver decodes over FPM exactly what it decodes from the kernel today.
 * Returns the message length, or 0 if it does not fit or is not a usable
 * nexthop.
 */
extern size_t fpm_fdb_nh_encode(const struct fpm_fdb_nh *nh, void *buf,
				size_t buflen);

struct fpm_remote_mac {
	int ifindex;		/* VXLAN device, or the access port of a local ES */
	uint8_t mac[ETH_ALEN];
	uint16_t vid;		/* 0 when the bridge is not VLAN aware */
	uint32_t vni;		/* 0 when not known */
	int vtep_family;	/* AF_INET or AF_INET6, 0 without a VTEP */
	uint8_t vtep[16];
	uint32_t nhg_id;	/* L2 nexthop group of a remote ES, 0 when none */
	bool del;
	bool sticky;		/* EVPN sticky (static) MAC, it may not move */
};

/*
 * Encode the AF_BRIDGE RTM_NEWNEIGH/RTM_DELNEIGH that fpmsyncd turns into an
 * APPL_DB VXLAN_FDB_TABLE entry, for a remote MAC zebra learnt from BGP EVPN.
 * Returns the message length, or 0 when it does not fit in buflen.
 *
 * This is zebra's own encoding (netlink_macfdb_update_ctx()) in mac-ext-learn
 * mode, which fpm mode runs, less NDA_PROTOCOL and NDA_MASTER, which fpmsyncd
 * does not read:
 *
 *   field        dynamic MAC                   sticky MAC
 *   ndm_ifindex  ifindex                       ifindex
 *   ndm_flags    NTF_MASTER | NTF_SELF |       NTF_MASTER | NTF_SELF |
 *                NTF_EXT_LEARNED               NTF_EXT_LEARNED | NTF_STICKY
 *   ndm_state    NUD_REACHABLE                 NUD_REACHABLE | NUD_NOARP
 *   NDA_LLADDR   MAC                           MAC
 *   NDA_NH_ID    nhg_id, when set; then no NDA_DST
 *   NDA_DST      VTEP, 4 or 16 bytes, when there is one
 *   NDA_VLAN     vid, when set
 *   NDA_SRC_VNI  vni, when set
 */
extern size_t fpm_mac_encode(const struct fpm_remote_mac *in, void *buf,
			     size_t buflen);

/*
 * A MAC zebra pins static on the local port of an Ethernet Segment for a host
 * the segment peer synced: on a VLAN with an L2VNI, a MAC only the peer has
 * learnt; on a VLAN with none, the MAC of a pure-L3 neighbour, so routed
 * traffic reaches the host there.
 */
struct fpm_mac_pin {
	int ifindex;		/* the Ethernet Segment port */
	uint8_t mac[ETH_ALEN];
	uint16_t vid;
};

/*
 * Encode a pin as zebra encodes a static local MAC (netlink_macfdb_update_ctx()
 * with DPLANE_MAC_SET_STATIC), less NDA_DST. fpmsyncd programs a MAC on an
 * Ethernet Segment port that has neither a VTEP nor a group against that port;
 * NUD_NOARP makes it static.
 *
 *   ndm_ifindex  the port
 *   ndm_flags    NTF_MASTER
 *   ndm_state    NUD_REACHABLE | NUD_NOARP
 *   NDA_LLADDR   MAC
 *   NDA_VLAN     VLAN
 *
 * Returns the message length, or 0 when it does not fit in buflen.
 */
extern size_t fpm_mac_pin_encode(const struct fpm_mac_pin *pin, bool del,
				 void *buf, size_t buflen);

/*
 * The peers of a local Ethernet Segment with their router MAC (pure-L3
 * multihoming), which fpmsyncd writes to APP_DB EVPN_ES_PEER_TABLE. These are
 * zebra's RTM_FPM_ADD/DEL_EVPN_ES_PEERS, FPM_EVPN_ES_PEER(_IFNAME) and struct
 * fpm_evpn_es_peer (zebra/kernel_netlink.h), repeated to keep this file free of
 * zebra headers; sonic-swss repeats them in fpmsyncd/fpm/fpm.h.
 */
#define FPM_ES_PEERS_ADD 161
#define FPM_ES_PEERS_DEL 162
#define FPM_ES_PEER_ATTR 1
#define FPM_ES_PEER_IFNAME_ATTR 2
#define FPM_ES_PEERS_MAX 10	/* ES_VTEP_MAX_CNT */
#define FPM_ES_IFNAMSIZ 16	/* IFNAMSIZ, with the NUL */

struct fpm_es_peer {
	uint8_t family;		/* AF_INET or AF_INET6 */
	uint8_t pad;
	uint8_t rmac[ETH_ALEN];
	uint8_t addr[16];	/* VTEP IP; 4 bytes used for AF_INET */
};

/*
 * Encode the peers of the Ethernet Segment on interface ifname:
 *
 *   nlmsg_type   FPM_ES_PEERS_ADD, or FPM_ES_PEERS_DEL when there are none
 *   body         int ifindex (struct evpn_es_peers_msg)
 *   attributes   FPM_ES_PEER_IFNAME_ATTR, ifname with its NUL, which names
 *                the port after it is gone; then one FPM_ES_PEER_ATTR per
 *                peer, a struct fpm_es_peer
 *
 * Returns the message length, or 0 when it does not fit, ifname is empty or
 * too long, or cnt is too large.
 */
extern size_t fpm_es_peers_encode(int ifindex, const char *ifname,
				  const struct fpm_es_peer *peers, uint32_t cnt,
				  void *buf, size_t buflen);

#endif /* _FPM_MAC_H */
