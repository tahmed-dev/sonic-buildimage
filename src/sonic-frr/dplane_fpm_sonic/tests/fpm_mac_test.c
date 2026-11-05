/*
 *  Copyright 2026 (c) Microsoft Corporation.
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *  http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 */

/**
 * @file fpm_mac_test.c
 * @brief Unit tests for the FPM MAC messages exchanged with fpmsyncd.
 *
 * fpm_mac_decode(), fpm_mac_encode(), fpm_mac_pin_encode() and
 * fpm_es_peers_encode() are the parts of the FPM MAC path that run without
 * zebra: everything else mutates the EVPN tables on zebra's main thread. The
 * decode tests build the messages fpmsyncd sends and check the decoded fields,
 * including the malformed cases that would otherwise install a zero MAC or a
 * wrong VLAN. The encode tests check every field fpmsyncd reads in the messages
 * it is sent.
 */

#include <arpa/inet.h>
#include <CUnit/Basic.h>
#include <CUnit/CUnit.h>
#include <linux/neighbour.h>
#include <linux/nexthop.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

#include "fpm_mac.h"

#define TEST_BUF_LEN 512

struct mac_msg {
	struct nlmsghdr n;
	struct ndmsg ndm;
	char buf[TEST_BUF_LEN];
};

static void msg_init(struct mac_msg *m, uint16_t type, uint32_t seq)
{
	memset(m, 0, sizeof(*m));
	m->n.nlmsg_len = NLMSG_LENGTH(sizeof(struct ndmsg));
	m->n.nlmsg_type = type;
	m->n.nlmsg_seq = seq;
	m->ndm.ndm_family = AF_BRIDGE;
}

static void msg_add_attr(struct mac_msg *m, int type, const void *data,
			 size_t len)
{
	struct rtattr *rta;

	rta = (struct rtattr *)((char *)&m->n + NLMSG_ALIGN(m->n.nlmsg_len));
	rta->rta_type = (unsigned short)type;
	rta->rta_len = (unsigned short)RTA_LENGTH(len);
	memcpy(RTA_DATA(rta), data, len);
	m->n.nlmsg_len = NLMSG_ALIGN(m->n.nlmsg_len) + RTA_ALIGN(rta->rta_len);
}

static const uint8_t kMac[ETH_ALEN] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};

static const uint8_t kMacs[3][ETH_ALEN] = {
	{0x00, 0x11, 0x22, 0x33, 0x44, 0x01},
	{0x00, 0x11, 0x22, 0x33, 0x44, 0x02},
	{0x00, 0x11, 0x22, 0x33, 0x44, 0x03},
};

static struct rtattr *msg_attr(struct mac_msg *m, int type)
{
	struct rtattr *rta;
	int len;

	rta = (struct rtattr *)((char *)&m->n +
				NLMSG_ALIGN(NLMSG_LENGTH(sizeof(struct ndmsg))));
	len = (int)(m->n.nlmsg_len - NLMSG_LENGTH(sizeof(struct ndmsg)));

	for (; RTA_OK(rta, len); rta = RTA_NEXT(rta, len))
		if (rta->rta_type == type)
			return rta;

	return NULL;
}

static void check_attr(struct mac_msg *m, int type, const void *data,
		       size_t len)
{
	struct rtattr *rta = msg_attr(m, type);

	CU_ASSERT_PTR_NOT_NULL_FATAL(rta);
	CU_ASSERT_EQUAL((size_t)RTA_PAYLOAD(rta), len);
	CU_ASSERT_EQUAL(memcmp(RTA_DATA(rta), data, len), 0);
}

static void test_decode_add(void)
{
	struct fpm_hw_mac out;
	struct mac_msg m;
	uint16_t vid = 100;

	msg_init(&m, RTM_NEWNEIGH, 7);
	m.ndm.ndm_ifindex = 42;
	msg_add_attr(&m, NDA_LLADDR, kMac, ETH_ALEN);
	msg_add_attr(&m, NDA_VLAN, &vid, sizeof(vid));

	CU_ASSERT_TRUE(fpm_mac_decode(&m.n, &out));
	CU_ASSERT_EQUAL(out.ifindex, 42);
	CU_ASSERT_EQUAL(out.vid, 100);
	CU_ASSERT_EQUAL(out.generation, 7);
	CU_ASSERT_FALSE(out.del);
	CU_ASSERT_FALSE(out.sticky);
	CU_ASSERT_EQUAL(memcmp(out.mac, kMac, ETH_ALEN), 0);
}

static void test_decode_del_and_sticky(void)
{
	struct fpm_hw_mac out;
	struct mac_msg m;

	msg_init(&m, RTM_DELNEIGH, 9);
	msg_add_attr(&m, NDA_LLADDR, kMac, ETH_ALEN);
	CU_ASSERT_TRUE(fpm_mac_decode(&m.n, &out));
	CU_ASSERT_TRUE(out.del);
	CU_ASSERT_EQUAL(out.generation, 9);

	/* Stickiness comes from NTF_STICKY in ndm_flags. */
	msg_init(&m, RTM_NEWNEIGH, 1);
	m.ndm.ndm_flags = NTF_STICKY;
	msg_add_attr(&m, NDA_LLADDR, kMac, ETH_ALEN);
	CU_ASSERT_TRUE(fpm_mac_decode(&m.n, &out));
	CU_ASSERT_TRUE(out.sticky);
	CU_ASSERT_FALSE(out.del);

	/* NUD_NOARP means "does not age", not "sticky". Treating it as sticky
	 * would set the EVPN sticky bit on every hardware-learnt MAC and stop
	 * those MACs from moving. */
	msg_init(&m, RTM_NEWNEIGH, 1);
	m.ndm.ndm_state = NUD_NOARP;
	msg_add_attr(&m, NDA_LLADDR, kMac, ETH_ALEN);
	CU_ASSERT_TRUE(fpm_mac_decode(&m.n, &out));
	CU_ASSERT_FALSE(out.sticky);

	/* The encoding actually on the wire: zebra and fpmsyncd both set
	 * NTF_STICKY and NUD_NOARP together for a sticky entry. */
	msg_init(&m, RTM_NEWNEIGH, 1);
	m.ndm.ndm_state = NUD_REACHABLE | NUD_NOARP;
	m.ndm.ndm_flags = NTF_MASTER | NTF_EXT_LEARNED | NTF_STICKY;
	msg_add_attr(&m, NDA_LLADDR, kMac, ETH_ALEN);
	CU_ASSERT_TRUE(fpm_mac_decode(&m.n, &out));
	CU_ASSERT_TRUE(out.sticky);
}

/* NDA_PROTOCOL is ignored: the FPM channel itself says where the MAC came from. */
static void test_decode_ignores_protocol(void)
{
	struct fpm_hw_mac out;
	struct mac_msg m;
	uint8_t proto = RTPROT_ZEBRA;

	msg_init(&m, RTM_NEWNEIGH, 3);
	msg_add_attr(&m, NDA_LLADDR, kMac, ETH_ALEN);
	msg_add_attr(&m, NDA_PROTOCOL, &proto, sizeof(proto));
	CU_ASSERT_TRUE(fpm_mac_decode(&m.n, &out));
	CU_ASSERT_EQUAL(out.generation, 3);
}

/* Without NDA_LLADDR there is no MAC to install; accepting the message would
 * install the all-zero MAC. */
static void test_decode_requires_lladdr(void)
{
	struct fpm_hw_mac out;
	struct mac_msg m;
	uint16_t vid = 100;

	msg_init(&m, RTM_NEWNEIGH, 1);
	msg_add_attr(&m, NDA_VLAN, &vid, sizeof(vid));

	CU_ASSERT_FALSE(fpm_mac_decode(&m.n, &out));
}

/* Three MACs on three ports and VLANs, a dynamic add, a sticky add and a
 * delete, each decoded on its own. */
static void test_decode_three_macs(void)
{
	static const struct {
		uint16_t type;
		int ifindex;
		uint16_t vid;
		uint8_t flags;
		uint16_t state;
		bool del;
		bool sticky;
	} c[3] = {
		{RTM_NEWNEIGH, 41, 100, NTF_MASTER | NTF_EXT_LEARNED,
		 NUD_REACHABLE, false, false},
		{RTM_NEWNEIGH, 42, 200, NTF_MASTER | NTF_EXT_LEARNED | NTF_STICKY,
		 NUD_REACHABLE | NUD_NOARP, false, true},
		{RTM_DELNEIGH, 43, 300, NTF_MASTER | NTF_EXT_LEARNED,
		 NUD_REACHABLE, true, false},
	};
	struct fpm_hw_mac out;
	struct mac_msg m;
	int i;

	for (i = 0; i < 3; i++) {
		msg_init(&m, c[i].type, 1);
		m.ndm.ndm_ifindex = c[i].ifindex;
		m.ndm.ndm_flags = c[i].flags;
		m.ndm.ndm_state = c[i].state;
		msg_add_attr(&m, NDA_LLADDR, kMacs[i], ETH_ALEN);
		msg_add_attr(&m, NDA_VLAN, &c[i].vid, sizeof(c[i].vid));

		CU_ASSERT_TRUE(fpm_mac_decode(&m.n, &out));
		CU_ASSERT_EQUAL(out.ifindex, c[i].ifindex);
		CU_ASSERT_EQUAL(out.vid, c[i].vid);
		CU_ASSERT_EQUAL(out.del, c[i].del);
		CU_ASSERT_EQUAL(out.sticky, c[i].sticky);
		CU_ASSERT_EQUAL(memcmp(out.mac, kMacs[i], ETH_ALEN), 0);
	}
}

/* Netlink uses RTM_NEWNEIGH for IP neighbours too. fpmsyncd sends only bridge
 * FDB entries, so anything else is rejected. */
static void test_decode_rejects_non_bridge(void)
{
	struct fpm_hw_mac out;
	struct mac_msg m;

	msg_init(&m, RTM_NEWNEIGH, 1);
	m.ndm.ndm_family = AF_INET;
	msg_add_attr(&m, NDA_LLADDR, kMac, ETH_ALEN);

	CU_ASSERT_FALSE(fpm_mac_decode(&m.n, &out));
}

static void test_decode_rejects_truncated_and_other_types(void)
{
	struct fpm_hw_mac out;
	struct mac_msg m;

	msg_init(&m, RTM_NEWNEIGH, 1);
	msg_add_attr(&m, NDA_LLADDR, kMac, ETH_ALEN);
	m.n.nlmsg_len = NLMSG_LENGTH(0);
	CU_ASSERT_FALSE(fpm_mac_decode(&m.n, &out));

	msg_init(&m, RTM_NEWROUTE, 1);
	msg_add_attr(&m, NDA_LLADDR, kMac, ETH_ALEN);
	CU_ASSERT_FALSE(fpm_mac_decode(&m.n, &out));
}

/* A short NDA_VLAN must not be read as a uint16, and must not leave a stale
 * VLAN behind either. */
static void test_decode_ignores_malformed_vlan(void)
{
	struct fpm_hw_mac out;
	struct mac_msg m;
	uint8_t short_vid = 5;

	msg_init(&m, RTM_NEWNEIGH, 1);
	msg_add_attr(&m, NDA_LLADDR, kMac, ETH_ALEN);
	msg_add_attr(&m, NDA_VLAN, &short_vid, sizeof(short_vid));

	CU_ASSERT_TRUE(fpm_mac_decode(&m.n, &out));
	CU_ASSERT_EQUAL(out.vid, 0);
}

/* A rejected message must not scribble on the caller's struct. */
static void test_decode_leaves_output_untouched_on_failure(void)
{
	struct fpm_hw_mac out;
	struct mac_msg m;

	memset(&out, 0xAB, sizeof(out));
	msg_init(&m, RTM_NEWNEIGH, 1);
	m.ndm.ndm_family = AF_INET;

	CU_ASSERT_FALSE(fpm_mac_decode(&m.n, &out));
	CU_ASSERT_EQUAL(out.ifindex, (int)0xABABABAB);
}

/*
 * The sweep decides purely on the generation stamp, so this predicate is the
 * whole retirement rule. Getting it wrong either deletes MACs the replay just
 * refreshed or never retires the ones it did not.
 */
static void test_stale_predicate(void)
{
	/* Refreshed by the replay that just ended. */
	CU_ASSERT_FALSE(fpm_mac_is_stale(true, 7, 7));

	/* Not refreshed: an older generation, or never stamped at all. */
	CU_ASSERT_TRUE(fpm_mac_is_stale(true, 6, 7));
	CU_ASSERT_TRUE(fpm_mac_is_stale(true, 0, 1));

	/* Learnt some other way, so not ours to remove however it is stamped. */
	CU_ASSERT_FALSE(fpm_mac_is_stale(false, 6, 7));
	CU_ASSERT_FALSE(fpm_mac_is_stale(false, 0, 1));

	/* Generations are compared for equality, so a wrap is not special. */
	CU_ASSERT_TRUE(fpm_mac_is_stale(true, 0xFFFFFFFFu, 1));
	CU_ASSERT_FALSE(fpm_mac_is_stale(true, 0xFFFFFFFFu, 0xFFFFFFFFu));
}


/*
 * The encoder below is the wire contract fpmsyncd parses. NHA_FDB is the part
 * that matters most: without it the receiver hands the message to the L3 route
 * path and publishes an Ethernet Segment as a real nexthop group.
 */
static const struct rtattr *nhg_attr(const struct nlmsghdr *n, int type)
{
	const struct nhmsg *nhm = (const struct nhmsg *)NLMSG_DATA(n);
	int len = (int)(n->nlmsg_len - NLMSG_LENGTH(sizeof(*nhm)));
	struct rtattr *rta =
		(struct rtattr *)(void *)((char *)nhm + NLMSG_ALIGN(sizeof(*nhm)));

	for (; RTA_OK(rta, len); rta = RTA_NEXT(rta, len)) {
		if (rta->rta_type == type)
			return rta;
	}

	return NULL;
}

static void test_fdb_nh_encode_vtep(void)
{
	struct fpm_fdb_nh nh;
	const struct nlmsghdr *n;
	const struct rtattr *rta;
	uint8_t buf[512];
	size_t len;

	memset(&nh, 0, sizeof(nh));
	nh.id = 4001;
	nh.family = AF_INET;
	nh.addr[0] = 10;
	nh.addr[1] = 1;
	nh.addr[2] = 1;
	nh.addr[3] = 1;

	len = fpm_fdb_nh_encode(&nh, buf, sizeof(buf));
	CU_ASSERT_NOT_EQUAL(len, 0);

	n = (const struct nlmsghdr *)buf;
	CU_ASSERT_EQUAL(n->nlmsg_type, RTM_NEWNEXTHOP);
	CU_ASSERT_TRUE((n->nlmsg_flags & NLM_F_CREATE) != 0);
	CU_ASSERT_EQUAL(((const struct nhmsg *)NLMSG_DATA(n))->nh_family, AF_INET);

	CU_ASSERT_PTR_NOT_NULL(nhg_attr(n, NHA_FDB));
	CU_ASSERT_PTR_NULL(nhg_attr(n, NHA_GROUP));

	rta = nhg_attr(n, NHA_ID);
	CU_ASSERT_PTR_NOT_NULL_FATAL(rta);
	CU_ASSERT_EQUAL(*(const uint32_t *)RTA_DATA(rta), 4001u);

	rta = nhg_attr(n, NHA_GATEWAY);
	CU_ASSERT_PTR_NOT_NULL_FATAL(rta);
	CU_ASSERT_EQUAL(RTA_PAYLOAD(rta), 4);
	CU_ASSERT_EQUAL(((const uint8_t *)RTA_DATA(rta))[0], 10);
}

static void test_fdb_nh_encode_vtep_v6(void)
{
	struct fpm_fdb_nh nh;
	const struct nlmsghdr *n;
	const struct rtattr *rta;
	uint8_t buf[512];

	memset(&nh, 0, sizeof(nh));
	nh.id = 4002;
	nh.family = AF_INET6;
	nh.addr[0] = 0x20;
	nh.addr[1] = 0x01;

	CU_ASSERT_NOT_EQUAL(fpm_fdb_nh_encode(&nh, buf, sizeof(buf)), 0);

	n = (const struct nlmsghdr *)buf;
	CU_ASSERT_EQUAL(((const struct nhmsg *)NLMSG_DATA(n))->nh_family, AF_INET6);

	rta = nhg_attr(n, NHA_GATEWAY);
	CU_ASSERT_PTR_NOT_NULL_FATAL(rta);
	CU_ASSERT_EQUAL(RTA_PAYLOAD(rta), 16);
}

static void test_fdb_nh_encode_group(void)
{
	const uint32_t members[] = {4001, 4002, 4003};
	struct fpm_fdb_nh nh;
	const struct nlmsghdr *n;
	const struct rtattr *rta;
	const struct nexthop_grp *grp;
	uint8_t buf[512];

	memset(&nh, 0, sizeof(nh));
	nh.id = 5000;
	nh.member_cnt = 3;
	nh.members = members;

	CU_ASSERT_NOT_EQUAL(fpm_fdb_nh_encode(&nh, buf, sizeof(buf)), 0);

	n = (const struct nlmsghdr *)buf;
	CU_ASSERT_EQUAL(((const struct nhmsg *)NLMSG_DATA(n))->nh_family, AF_UNSPEC);
	CU_ASSERT_PTR_NOT_NULL(nhg_attr(n, NHA_FDB));
	CU_ASSERT_PTR_NULL(nhg_attr(n, NHA_GATEWAY));

	rta = nhg_attr(n, NHA_GROUP);
	CU_ASSERT_PTR_NOT_NULL_FATAL(rta);
	CU_ASSERT_EQUAL(RTA_PAYLOAD(rta) / sizeof(struct nexthop_grp), 3);

	grp = (const struct nexthop_grp *)RTA_DATA(rta);
	CU_ASSERT_EQUAL(grp[0].id, 4001u);
	CU_ASSERT_EQUAL(grp[1].id, 4002u);
	CU_ASSERT_EQUAL(grp[2].id, 4003u);
}

/* A delete still has to be recognisable as an FDB nexthop, or the receiver
 * sends it to the route path and deletes an unrelated L3 group. */
static void test_fdb_nh_encode_delete(void)
{
	struct fpm_fdb_nh nh;
	const struct nlmsghdr *n;
	uint8_t buf[512];

	memset(&nh, 0, sizeof(nh));
	nh.id = 4001;
	nh.del = true;

	CU_ASSERT_NOT_EQUAL(fpm_fdb_nh_encode(&nh, buf, sizeof(buf)), 0);

	n = (const struct nlmsghdr *)buf;
	CU_ASSERT_EQUAL(n->nlmsg_type, RTM_DELNEXTHOP);
	CU_ASSERT_TRUE((n->nlmsg_flags & NLM_F_CREATE) == 0);
	CU_ASSERT_PTR_NOT_NULL(nhg_attr(n, NHA_ID));
	CU_ASSERT_PTR_NOT_NULL(nhg_attr(n, NHA_FDB));
	CU_ASSERT_PTR_NULL(nhg_attr(n, NHA_GATEWAY));
	CU_ASSERT_PTR_NULL(nhg_attr(n, NHA_GROUP));
}

static void test_fdb_nh_encode_rejects_unusable(void)
{
	const uint32_t members[FPM_FDB_NH_MAX_MEMBERS + 1] = {0};
	struct fpm_fdb_nh nh;
	uint8_t buf[512];

	/* Neither a VTEP nor a group: the receiver could not resolve it. */
	memset(&nh, 0, sizeof(nh));
	nh.id = 4001;
	CU_ASSERT_EQUAL(fpm_fdb_nh_encode(&nh, buf, sizeof(buf)), 0);

	/* More members than an Ethernet Segment can hold. */
	memset(&nh, 0, sizeof(nh));
	nh.id = 5000;
	nh.member_cnt = FPM_FDB_NH_MAX_MEMBERS + 1;
	nh.members = members;
	CU_ASSERT_EQUAL(fpm_fdb_nh_encode(&nh, buf, sizeof(buf)), 0);

	/* Truncated buffer must fail rather than emit a short message. */
	memset(&nh, 0, sizeof(nh));
	nh.id = 4001;
	nh.family = AF_INET;
	CU_ASSERT_EQUAL(fpm_fdb_nh_encode(&nh, buf, 4), 0);

	CU_ASSERT_EQUAL(fpm_fdb_nh_encode(NULL, buf, sizeof(buf)), 0);
	CU_ASSERT_EQUAL(fpm_fdb_nh_encode(&nh, NULL, sizeof(buf)), 0);
}

/* Three remote MACs: a dynamic one behind an IPv4 VTEP, a sticky one behind an
 * IPv6 VTEP, and one behind a remote Ethernet Segment's nexthop group, which
 * replaces the VTEP. */
static void test_encode_three_remote_macs(void)
{
	static const uint8_t vtep4[4] = {10, 0, 0, 1};
	static const uint8_t vtep6[16] = {0xfd, 0, 0, 0, 0, 0, 0, 0,
					  0, 0, 0, 0, 0, 0, 0, 2};
	struct fpm_remote_mac in[3];
	struct mac_msg m;
	uint32_t nhg;
	size_t len;
	int i;

	memset(in, 0, sizeof(in));
	for (i = 0; i < 3; i++) {
		in[i].ifindex = 10 + i;
		memcpy(in[i].mac, kMacs[i], ETH_ALEN);
		in[i].vid = (uint16_t)(100 * (i + 1));
		in[i].vni = (uint32_t)(10100 + 100 * i);
	}
	in[0].vtep_family = AF_INET;
	memcpy(in[0].vtep, vtep4, sizeof(vtep4));
	in[1].vtep_family = AF_INET6;
	memcpy(in[1].vtep, vtep6, sizeof(vtep6));
	in[1].sticky = true;
	in[2].vtep_family = AF_INET;
	memcpy(in[2].vtep, vtep4, sizeof(vtep4));
	in[2].nhg_id = 536870913;

	for (i = 0; i < 3; i++) {
		memset(&m, 0xAB, sizeof(m));
		len = fpm_mac_encode(&in[i], &m, sizeof(m));
		CU_ASSERT_EQUAL_FATAL(len, NLMSG_ALIGN(m.n.nlmsg_len));
		CU_ASSERT_EQUAL(m.n.nlmsg_type, RTM_NEWNEIGH);
		CU_ASSERT_EQUAL(m.n.nlmsg_flags,
				NLM_F_REQUEST | NLM_F_CREATE | NLM_F_REPLACE);
		CU_ASSERT_EQUAL(m.ndm.ndm_family, AF_BRIDGE);
		CU_ASSERT_EQUAL(m.ndm.ndm_ifindex, in[i].ifindex);
		check_attr(&m, NDA_LLADDR, kMacs[i], ETH_ALEN);
		check_attr(&m, NDA_VLAN, &in[i].vid, sizeof(in[i].vid));
		check_attr(&m, NDA_SRC_VNI, &in[i].vni, sizeof(in[i].vni));

		if (in[i].sticky) {
			CU_ASSERT_EQUAL(m.ndm.ndm_flags,
					NTF_MASTER | NTF_SELF | NTF_EXT_LEARNED |
						NTF_STICKY);
			CU_ASSERT_EQUAL(m.ndm.ndm_state,
					NUD_REACHABLE | NUD_NOARP);
		} else {
			CU_ASSERT_EQUAL(m.ndm.ndm_flags,
					NTF_MASTER | NTF_SELF | NTF_EXT_LEARNED);
			CU_ASSERT_EQUAL(m.ndm.ndm_state, NUD_REACHABLE);
		}
	}

	fpm_mac_encode(&in[0], &m, sizeof(m));
	check_attr(&m, NDA_DST, vtep4, sizeof(vtep4));
	CU_ASSERT_PTR_NULL(msg_attr(&m, NDA_NH_ID));

	fpm_mac_encode(&in[1], &m, sizeof(m));
	check_attr(&m, NDA_DST, vtep6, sizeof(vtep6));

	fpm_mac_encode(&in[2], &m, sizeof(m));
	nhg = 536870913;
	check_attr(&m, NDA_NH_ID, &nhg, sizeof(nhg));
	CU_ASSERT_PTR_NULL(msg_attr(&m, NDA_DST));
}

/* A delete carries the same fields as the add, without NLM_F_CREATE. */
static void test_encode_delete(void)
{
	struct fpm_remote_mac in;
	struct mac_msg m;

	memset(&in, 0, sizeof(in));
	in.ifindex = 10;
	memcpy(in.mac, kMac, ETH_ALEN);
	in.vtep_family = AF_INET;
	in.vtep[0] = 10;
	in.vtep[3] = 1;
	in.del = true;

	CU_ASSERT_TRUE(fpm_mac_encode(&in, &m, sizeof(m)) > 0);
	CU_ASSERT_EQUAL(m.n.nlmsg_type, RTM_DELNEIGH);
	CU_ASSERT_EQUAL(m.n.nlmsg_flags, NLM_F_REQUEST);
	check_attr(&m, NDA_LLADDR, kMac, ETH_ALEN);
	CU_ASSERT_PTR_NOT_NULL(msg_attr(&m, NDA_DST));
}

/* A MAC on an Ethernet Segment this switch also has goes against the local
 * access port, with neither a VTEP nor a group, and an unset VLAN or VNI is not
 * sent at all. */
static void test_encode_omits_unset_fields(void)
{
	struct fpm_remote_mac in;
	struct mac_msg m;

	memset(&in, 0, sizeof(in));
	in.ifindex = 20;
	memcpy(in.mac, kMac, ETH_ALEN);

	CU_ASSERT_TRUE(fpm_mac_encode(&in, &m, sizeof(m)) > 0);
	check_attr(&m, NDA_LLADDR, kMac, ETH_ALEN);
	CU_ASSERT_PTR_NULL(msg_attr(&m, NDA_DST));
	CU_ASSERT_PTR_NULL(msg_attr(&m, NDA_NH_ID));
	CU_ASSERT_PTR_NULL(msg_attr(&m, NDA_VLAN));
	CU_ASSERT_PTR_NULL(msg_attr(&m, NDA_SRC_VNI));
}

/* A message that does not fit is not sent in part. */
static void test_encode_rejects_short_buffer(void)
{
	struct fpm_remote_mac in;
	struct mac_msg m;

	memset(&in, 0, sizeof(in));
	memcpy(in.mac, kMac, ETH_ALEN);
	in.vtep_family = AF_INET6;

	CU_ASSERT_EQUAL(fpm_mac_encode(&in, &m, NLMSG_LENGTH(sizeof(struct ndmsg))
						    + RTA_SPACE(ETH_ALEN)),
			0);
	CU_ASSERT_EQUAL(fpm_mac_encode(&in, &m, sizeof(struct nlmsghdr)), 0);
	CU_ASSERT_EQUAL(fpm_mac_encode(NULL, &m, sizeof(m)), 0);
}

static void pin_init(struct fpm_mac_pin *pin)
{
	memset(pin, 0, sizeof(*pin));
	pin->ifindex = 77;
	pin->vid = 200;
	memcpy(pin->mac, kMac, ETH_ALEN);
}

/* fpmsyncd programs a MAC against its Ethernet Segment port only when the
 * message has neither a VTEP nor a group, so a pin carries neither; NUD_NOARP
 * makes it static. */
static void test_pin_encode(void)
{
	struct fpm_mac_pin pin;
	struct mac_msg m;
	size_t len;

	pin_init(&pin);
	memset(&m, 0xAB, sizeof(m));
	len = fpm_mac_pin_encode(&pin, false, &m, sizeof(m));
	CU_ASSERT_EQUAL_FATAL(len, NLMSG_ALIGN(m.n.nlmsg_len));
	CU_ASSERT_EQUAL(m.n.nlmsg_type, RTM_NEWNEIGH);
	CU_ASSERT_EQUAL(m.n.nlmsg_flags,
			NLM_F_REQUEST | NLM_F_CREATE | NLM_F_REPLACE);
	CU_ASSERT_EQUAL(m.ndm.ndm_family, AF_BRIDGE);
	CU_ASSERT_EQUAL(m.ndm.ndm_ifindex, 77);
	CU_ASSERT_EQUAL(m.ndm.ndm_flags, NTF_MASTER);
	CU_ASSERT_EQUAL(m.ndm.ndm_state, NUD_REACHABLE | NUD_NOARP);
	check_attr(&m, NDA_LLADDR, kMac, ETH_ALEN);
	check_attr(&m, NDA_VLAN, &pin.vid, sizeof(pin.vid));
	CU_ASSERT_PTR_NULL(msg_attr(&m, NDA_DST));
	CU_ASSERT_PTR_NULL(msg_attr(&m, NDA_NH_ID));
	CU_ASSERT_PTR_NULL(msg_attr(&m, NDA_SRC_VNI));
}

/* Removing a pin names the same port, MAC and VLAN, without NLM_F_CREATE. */
static void test_pin_encode_delete(void)
{
	struct fpm_mac_pin pin;
	struct mac_msg m;

	pin_init(&pin);
	CU_ASSERT_TRUE(fpm_mac_pin_encode(&pin, true, &m, sizeof(m)) > 0);
	CU_ASSERT_EQUAL(m.n.nlmsg_type, RTM_DELNEIGH);
	CU_ASSERT_EQUAL(m.n.nlmsg_flags, NLM_F_REQUEST);
	CU_ASSERT_EQUAL(m.ndm.ndm_ifindex, 77);
	check_attr(&m, NDA_LLADDR, kMac, ETH_ALEN);
	check_attr(&m, NDA_VLAN, &pin.vid, sizeof(pin.vid));
}

/* A pin that does not fit is not sent in part. */
static void test_pin_encode_rejects_short_buffer(void)
{
	struct fpm_mac_pin pin;
	struct mac_msg m;

	pin_init(&pin);
	CU_ASSERT_EQUAL(fpm_mac_pin_encode(&pin, false, &m,
					   NLMSG_LENGTH(sizeof(struct ndmsg)) +
						   RTA_SPACE(ETH_ALEN)),
			0);
	CU_ASSERT_EQUAL(fpm_mac_pin_encode(&pin, false, &m,
					   sizeof(struct nlmsghdr)),
			0);
	CU_ASSERT_EQUAL(fpm_mac_pin_encode(NULL, false, &m, sizeof(m)), 0);
}

struct es_peers_msg {
	struct nlmsghdr n;
	int ifindex;
	char buf[TEST_BUF_LEN];
};

static void es_peer_init(struct fpm_es_peer *p, int family, const char *ip,
			 uint8_t last)
{
	memset(p, 0, sizeof(*p));
	p->family = (uint8_t)family;
	memcpy(p->rmac, kMac, ETH_ALEN);
	p->rmac[ETH_ALEN - 1] = last;
	CU_ASSERT_EQUAL(inet_pton(family, ip, p->addr), 1);
}

static struct rtattr *es_peers_first_attr(struct es_peers_msg *m, int *len)
{
	*len = (int)(m->n.nlmsg_len - NLMSG_LENGTH(sizeof(int)));
	return (struct rtattr *)((char *)&m->n +
				 NLMSG_ALIGN(NLMSG_LENGTH(sizeof(int))));
}

static const char kEsIfname[] = "PortChannel1";

/* The port name comes first, as fpmsyncd's key; then each peer as a fixed
 * 24-byte struct, in the order sent. */
static void test_es_peers_encode(void)
{
	struct fpm_es_peer peers[2];
	struct es_peers_msg m;
	struct rtattr *rta;
	int len, n = 0;
	size_t mlen;

	CU_ASSERT_EQUAL(sizeof(struct fpm_es_peer), 24);
	es_peer_init(&peers[0], AF_INET, "10.1.0.33", 0x01);
	es_peer_init(&peers[1], AF_INET6, "fc00:1::33", 0x02);
	memset(&m, 0xAB, sizeof(m));
	mlen = fpm_es_peers_encode(42, kEsIfname, peers, 2, &m, sizeof(m));
	CU_ASSERT_EQUAL_FATAL(mlen, NLMSG_ALIGN(m.n.nlmsg_len));
	CU_ASSERT_EQUAL(mlen, NLMSG_SPACE(sizeof(int)) +
				      RTA_SPACE(sizeof(kEsIfname)) +
				      2 * RTA_SPACE(sizeof(struct fpm_es_peer)));
	CU_ASSERT_EQUAL(m.n.nlmsg_type, FPM_ES_PEERS_ADD);
	CU_ASSERT_EQUAL(m.n.nlmsg_type, 150);
	CU_ASSERT_EQUAL(m.n.nlmsg_flags,
			NLM_F_REQUEST | NLM_F_CREATE | NLM_F_REPLACE);
	CU_ASSERT_EQUAL(m.n.nlmsg_seq, 0);
	CU_ASSERT_EQUAL(m.ifindex, 42);

	rta = es_peers_first_attr(&m, &len);
	CU_ASSERT_FATAL(RTA_OK(rta, len));
	CU_ASSERT_EQUAL(rta->rta_type, FPM_ES_PEER_IFNAME_ATTR);
	CU_ASSERT_EQUAL((size_t)RTA_PAYLOAD(rta), sizeof(kEsIfname));
	CU_ASSERT_STRING_EQUAL((const char *)RTA_DATA(rta), kEsIfname);

	for (rta = RTA_NEXT(rta, len); RTA_OK(rta, len);
	     rta = RTA_NEXT(rta, len), n++) {
		CU_ASSERT_FATAL(n < 2);
		CU_ASSERT_EQUAL(rta->rta_type, FPM_ES_PEER_ATTR);
		CU_ASSERT_EQUAL((size_t)RTA_PAYLOAD(rta),
				sizeof(struct fpm_es_peer));
		CU_ASSERT_EQUAL(memcmp(RTA_DATA(rta), &peers[n],
				       sizeof(struct fpm_es_peer)),
				0);
	}
	CU_ASSERT_EQUAL(n, 2);
	CU_ASSERT_EQUAL(len, 0);
}

/* An ES with no peers left is a delete carrying the ifindex and the name
 * only, so it names a port that is already gone. */
static void test_es_peers_encode_delete(void)
{
	struct es_peers_msg m;
	struct rtattr *rta;
	int len;

	memset(&m, 0xAB, sizeof(m));
	CU_ASSERT_EQUAL(fpm_es_peers_encode(42, kEsIfname, NULL, 0, &m,
					    sizeof(m)),
			NLMSG_SPACE(sizeof(int)) +
				RTA_SPACE(sizeof(kEsIfname)));
	CU_ASSERT_EQUAL(m.n.nlmsg_type, FPM_ES_PEERS_DEL);
	CU_ASSERT_EQUAL(m.n.nlmsg_type, 151);
	CU_ASSERT_EQUAL(m.n.nlmsg_flags, NLM_F_REQUEST);
	CU_ASSERT_EQUAL(m.ifindex, 42);

	rta = es_peers_first_attr(&m, &len);
	CU_ASSERT_FATAL(RTA_OK(rta, len));
	CU_ASSERT_EQUAL(rta->rta_type, FPM_ES_PEER_IFNAME_ATTR);
	CU_ASSERT_STRING_EQUAL((const char *)RTA_DATA(rta), kEsIfname);
	rta = RTA_NEXT(rta, len);
	CU_ASSERT_FALSE(RTA_OK(rta, len));
}

/* A peer list that does not fit, or is longer than zebra keeps, is not sent
 * in part. */
static void test_es_peers_encode_rejects(void)
{
	struct fpm_es_peer peers[FPM_ES_PEERS_MAX + 1];
	struct es_peers_msg m;
	uint32_t i;

	for (i = 0; i <= FPM_ES_PEERS_MAX; i++)
		es_peer_init(&peers[i], AF_INET, "10.1.0.33", (uint8_t)i);

	CU_ASSERT_TRUE(fpm_es_peers_encode(42, kEsIfname, peers,
					   FPM_ES_PEERS_MAX, &m, sizeof(m)) > 0);
	CU_ASSERT_EQUAL(fpm_es_peers_encode(42, kEsIfname, peers,
					    FPM_ES_PEERS_MAX + 1, &m,
					    sizeof(m)),
			0);
	CU_ASSERT_EQUAL(fpm_es_peers_encode(42, kEsIfname, peers, 2, &m,
					    NLMSG_SPACE(sizeof(int)) +
						    RTA_SPACE(sizeof(kEsIfname)) +
						    RTA_SPACE(sizeof(peers[0]))),
			0);
	CU_ASSERT_EQUAL(fpm_es_peers_encode(42, kEsIfname, NULL, 0, &m,
					    NLMSG_SPACE(sizeof(int)) +
						    RTA_SPACE(sizeof(kEsIfname)) -
						    1),
			0);
	CU_ASSERT_EQUAL(fpm_es_peers_encode(42, kEsIfname, NULL, 1, &m,
					    sizeof(m)),
			0);
	CU_ASSERT_EQUAL(fpm_es_peers_encode(42, kEsIfname, peers, 1, NULL,
					    sizeof(m)),
			0);
	CU_ASSERT_EQUAL(fpm_es_peers_encode(42, NULL, peers, 1, &m, sizeof(m)),
			0);
	CU_ASSERT_EQUAL(fpm_es_peers_encode(42, "", peers, 1, &m, sizeof(m)),
			0);
	CU_ASSERT_EQUAL(fpm_es_peers_encode(42, "PortChannel12345", peers, 1,
					    &m, sizeof(m)),
			0);
	CU_ASSERT_TRUE(fpm_es_peers_encode(42, "PortChannel1234", peers, 1, &m,
					   sizeof(m)) > 0);
}

int main(void)
{
	CU_pSuite suite;
	if (CU_initialize_registry() != CUE_SUCCESS)
		return CU_get_error();

	suite = CU_add_suite("FPM MAC encode and decode", NULL, NULL);
	if (!suite)
		goto fail;

	if (!CU_add_test(suite, "add decodes all fields", test_decode_add) ||
	    !CU_add_test(suite, "delete and sticky", test_decode_del_and_sticky) ||
	    !CU_add_test(suite, "NDA_PROTOCOL ignored", test_decode_ignores_protocol) ||
	    !CU_add_test(suite, "three MACs decoded", test_decode_three_macs) ||
	    !CU_add_test(suite, "NDA_LLADDR required",
			 test_decode_requires_lladdr) ||
	    !CU_add_test(suite, "non-bridge rejected",
			 test_decode_rejects_non_bridge) ||
	    !CU_add_test(suite, "truncated and wrong type rejected",
			 test_decode_rejects_truncated_and_other_types) ||
	    !CU_add_test(suite, "malformed NDA_VLAN ignored",
			 test_decode_ignores_malformed_vlan) ||
	    !CU_add_test(suite, "output untouched on failure",
			 test_decode_leaves_output_untouched_on_failure) ||
	    !CU_add_test(suite, "fdb nexthop vtep encoded",
			 test_fdb_nh_encode_vtep) ||
	    !CU_add_test(suite, "fdb nexthop ipv6 vtep encoded",
			 test_fdb_nh_encode_vtep_v6) ||
	    !CU_add_test(suite, "fdb nexthop group encoded",
			 test_fdb_nh_encode_group) ||
	    !CU_add_test(suite, "fdb nexthop delete encoded",
			 test_fdb_nh_encode_delete) ||
	    !CU_add_test(suite, "fdb nexthop unusable rejected",
			 test_fdb_nh_encode_rejects_unusable) ||
	    !CU_add_test(suite, "stale predicate", test_stale_predicate) ||
	    !CU_add_test(suite, "three remote MACs encoded",
			 test_encode_three_remote_macs) ||
	    !CU_add_test(suite, "remote MAC delete", test_encode_delete) ||
	    !CU_add_test(suite, "unset fields not sent",
			 test_encode_omits_unset_fields) ||
	    !CU_add_test(suite, "short buffer rejected",
			 test_encode_rejects_short_buffer) ||
	    !CU_add_test(suite, "pin encoded", test_pin_encode) ||
	    !CU_add_test(suite, "pin delete", test_pin_encode_delete) ||
	    !CU_add_test(suite, "pin short buffer rejected",
			 test_pin_encode_rejects_short_buffer) ||
	    !CU_add_test(suite, "ES peers encoded", test_es_peers_encode) ||
	    !CU_add_test(suite, "ES peers delete",
			 test_es_peers_encode_delete) ||
	    !CU_add_test(suite, "ES peers unusable rejected",
			 test_es_peers_encode_rejects))
		goto fail;

	CU_basic_set_mode(CU_BRM_SILENT);
	CU_basic_run_tests();

	if (CU_get_number_of_failures() != 0)
		goto fail;

	puts("fpm_mac_test: PASS");
	CU_cleanup_registry();
	return 0;

fail:
	CU_cleanup_registry();
	return 1;
}
