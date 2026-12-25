#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/udp.h>
#include <linux/tcp.h>
#include <linux/skbuff.h>
#include <linux/string.h>
#include <linux/atomic.h>
#include <linux/ctype.h>
#include <linux/spinlock.h>
#include <linux/jiffies.h>
#include <linux/in.h>
#include <linux/in6.h>
#include <net/ipv6.h>
#include "study_internal.h"

/* 1. Module state */
static atomic_t blocking_enabled = ATOMIC_INIT(0);
static atomic_t blocked_count    = ATOMIC_INIT(0);
static unsigned long last_ip_count_jiffies;

/* 2. Blocked keyword list (matches original study_netfilter.c; YouTube allowed) */
static const char *blocked_domains[] = {
	/* Social Media */
	"instagram",
	"tiktok",
	"facebook",
	"reddit",
	"twitter",

	/* Pinterest & its image/short-link domains */
	"pinterest",
	"pinimg",
	".pin.it",

	/* Gaming catch-all keywords */
	"game",
	"arcade",

	/* Major gaming sites without the word "game" */
	"friv",
	"poki",
	"miniclip",
	"roblox",
	"steam",
	"twitch",
	"itch.io",
	"kongregate",
	".y8.com",

	NULL /* Must always stay last */
};

/* 3. Ring cache of resolved IPv4/IPv6 addresses for blocked domains */
#define MAX_BLOCKED_IPS 256

static DEFINE_SPINLOCK(ip_lock);
static __be32 blocked_ip4[MAX_BLOCKED_IPS];
static unsigned int ip4_count;
static unsigned int ip4_next;

#if IS_ENABLED(CONFIG_IPV6)
static struct in6_addr blocked_ip6[MAX_BLOCKED_IPS];
static unsigned int ip6_count;
static unsigned int ip6_next;
#endif

static inline u16 read_be16(const u8 *p)
{
	return ((u16)p[0] << 8) | p[1];
}

static const char *allowed_domains[] = {
	".mozgcp.net",
	".mozilla.",
	".firefox.com",
	".ubuntu.com",
	".canonical.com",
	".spotify.com",
	".open-meteo.com",
	NULL
};

static bool is_blocked_domain(const char *domain)
{
	unsigned int i;

	if (!domain || !domain[0])
		return false;

	for (i = 0; allowed_domains[i] != NULL; i++) {
		if (strstr(domain, allowed_domains[i]) != NULL)
			return false;
	}

	for (i = 0; blocked_domains[i] != NULL; i++) {
		if (strstr(domain, blocked_domains[i]) != NULL)
			return true;
	}
	return false;
}

static bool is_skip_ip4(__be32 ip)
{
	u32 h = ntohl(ip);

	if ((h & 0xFF000000U) == 0x00000000U) return true; /* 0.0.0.0/8 */
	if ((h & 0xFF000000U) == 0x7F000000U) return true; /* 127.0.0.0/8 (incl. 127.0.0.53) */
	if ((h & 0xFF000000U) == 0x0A000000U) return true; /* 10.0.0.0/8 (VirtualBox NAT) */
	if ((h & 0xFFF00000U) == 0xAC100000U) return true; /* 172.16.0.0/12 */
	if ((h & 0xFFFF0000U) == 0xC0A80000U) return true; /* 192.168.0.0/16 */
	if ((h & 0xFFFF0000U) == 0xA9FE0000U) return true; /* 169.254.0.0/16 */
	if ((h & 0xF0000000U) == 0xE0000000U) return true; /* multicast / reserved */
	return false;
}

static void add_blocked_ip4(__be32 ip)
{
	unsigned long flags;
	unsigned int i;

	if (is_skip_ip4(ip))
		return;

	spin_lock_irqsave(&ip_lock, flags);
	for (i = 0; i < ip4_count; i++) {
		if (blocked_ip4[i] == ip) {
			spin_unlock_irqrestore(&ip_lock, flags);
			return;
		}
	}
	if (ip4_count < MAX_BLOCKED_IPS) {
		blocked_ip4[ip4_count++] = ip;
	} else {
		blocked_ip4[ip4_next] = ip;
		ip4_next = (ip4_next + 1) % MAX_BLOCKED_IPS;
	}
	spin_unlock_irqrestore(&ip_lock, flags);

	pr_info_ratelimited("[STUDY_NF] Cached blocked IPv4: %pI4\n", &ip);
}

static bool is_blocked_ip4(__be32 ip)
{
	unsigned long flags;
	unsigned int i;
	bool found = false;

	spin_lock_irqsave(&ip_lock, flags);
	for (i = 0; i < ip4_count; i++) {
		if (blocked_ip4[i] == ip) {
			found = true;
			break;
		}
	}
	spin_unlock_irqrestore(&ip_lock, flags);
	return found;
}

#if IS_ENABLED(CONFIG_IPV6)
static bool is_skip_ip6(const struct in6_addr *ip)
{
	if (ipv6_addr_any(ip) || ipv6_addr_loopback(ip))
		return true;
	if ((ip->s6_addr[0] & 0xFE) == 0xFC)
		return true; /* fc00::/7 ULA */
	if (ip->s6_addr[0] == 0xFE && (ip->s6_addr[1] & 0xC0) == 0x80)
		return true; /* fe80::/10 link-local */
	if (ip->s6_addr[0] == 0xFF)
		return true; /* ff00::/8 multicast */
	return false;
}

static void add_blocked_ip6(const struct in6_addr *ip)
{
	unsigned long flags;
	unsigned int i;

	if (is_skip_ip6(ip))
		return;

	spin_lock_irqsave(&ip_lock, flags);
	for (i = 0; i < ip6_count; i++) {
		if (ipv6_addr_equal(&blocked_ip6[i], ip)) {
			spin_unlock_irqrestore(&ip_lock, flags);
			return;
		}
	}
	if (ip6_count < MAX_BLOCKED_IPS) {
		blocked_ip6[ip6_count++] = *ip;
	} else {
		blocked_ip6[ip6_next] = *ip;
		ip6_next = (ip6_next + 1) % MAX_BLOCKED_IPS;
	}
	spin_unlock_irqrestore(&ip_lock, flags);

	pr_info_ratelimited("[STUDY_NF] Cached blocked IPv6: %pI6c\n", ip);
}

static bool is_blocked_ip6(const struct in6_addr *ip)
{
	unsigned long flags;
	unsigned int i;
	bool found = false;

	spin_lock_irqsave(&ip_lock, flags);
	for (i = 0; i < ip6_count; i++) {
		if (ipv6_addr_equal(&blocked_ip6[i], ip)) {
			found = true;
			break;
		}
	}
	spin_unlock_irqrestore(&ip_lock, flags);
	return found;
}
#endif

static void count_ip_block(bool force_count)
{
	unsigned long now = jiffies;
	unsigned long prev = READ_ONCE(last_ip_count_jiffies);

	if (force_count || time_after(now, prev + HZ)) {
		WRITE_ONCE(last_ip_count_jiffies, now);
		atomic_inc(&blocked_count);
	}
}

/* 4. Bounded DNS name decoder (handles compression pointers, prepends '.') */
static int dns_decode_name(const struct sk_buff *skb,
			   unsigned int dns_off,
			   unsigned int start_off,
			   char *out,
			   unsigned int out_size,
			   unsigned int *after_off)
{
	unsigned int cur = start_off;
	unsigned int out_pos = 0;
	unsigned int jumps = 0;
	unsigned int steps = 0;
	bool jumped = false;

	if (!out || out_size < 2)
		return -1;

	while (steps++ < 128) {
		u8 b;
		const u8 *p = skb_header_pointer(skb, cur, 1, &b);

		if (!p)
			return -1;
		if (*p == 0) {
			if (!jumped && after_off)
				*after_off = cur + 1;
			out[out_pos] = '\0';
			return 0;
		}
		if ((*p & 0xC0) == 0xC0) {
			u8 b2;
			const u8 *p2 = skb_header_pointer(skb, cur + 1, 1, &b2);
			unsigned int ptr;

			if (!p2 || ++jumps > 8)
				return -1;
			if (!jumped && after_off) {
				*after_off = cur + 2;
				jumped = true;
			}
			ptr = (((unsigned int)(*p & 0x3F)) << 8) | *p2;
			if (ptr < 12 || ptr >= skb->len || dns_off >= skb->len - ptr)
				return -1;
			cur = dns_off + ptr;
			continue;
		}
		if (*p > 63)
			return -1;

		{
			unsigned int llen = *p;
			u8 lbuf[64];
			const u8 *lp;
			unsigned int j;

			if (llen > skb->len || cur + 1 > skb->len - llen)
				return -1;
			lp = skb_header_pointer(skb, cur + 1, llen, lbuf);
			if (!lp)
				return -1;
			if (out_pos < out_size - 1)
				out[out_pos++] = '.';
			for (j = 0; j < llen && out_pos < out_size - 1; j++) {
				unsigned char c = lp[j];

				out[out_pos++] = (c >= 32 && c <= 126) ? tolower(c) : '.';
			}
			cur += 1 + llen;
		}
	}
	return -1;
}

static bool dns_query_blocked(const struct sk_buff *skb,
			      unsigned int dns_off,
			      char *qname_out,
			      unsigned int qname_size)
{
	u8 dhbuf[12];
	const u8 *dh;
	u16 flags, qdcount;

	dh = skb_header_pointer(skb, dns_off, sizeof(dhbuf), dhbuf);
	if (!dh)
		return false;

	flags = read_be16(dh + 2);
	qdcount = read_be16(dh + 4);
	if ((flags & 0x8000) || qdcount == 0)
		return false;

	if (dns_decode_name(skb, dns_off, dns_off + 12, qname_out, qname_size, NULL) != 0)
		return false;

	return is_blocked_domain(qname_out);
}

/* Passive snooper: runs in LOCAL_IN even during IDLE/REST so IPs are cached */
static void snoop_dns_response(const struct sk_buff *skb, unsigned int dns_off)
{
	u8 dhbuf[12];
	const u8 *dh;
	u16 flags, qdcount, ancount, i;
	unsigned int off, after;
	char name_buf[256];
	bool query_blocked = false;

	dh = skb_header_pointer(skb, dns_off, sizeof(dhbuf), dhbuf);
	if (!dh)
		return;

	flags = read_be16(dh + 2);
	if (!(flags & 0x8000) || (flags & 0x000F) != 0)
		return;

	qdcount = read_be16(dh + 4);
	ancount = read_be16(dh + 6);
	if (qdcount > 8 || ancount == 0 || ancount > 64)
		return;

	off = dns_off + 12;
	for (i = 0; i < qdcount; i++) {
		if (dns_decode_name(skb, dns_off, off, name_buf, sizeof(name_buf), &after) != 0)
			return;
		if (qdcount == 1 && is_blocked_domain(name_buf))
			query_blocked = true;
		if (after + 4 > skb->len)
			return;
		off = after + 4;
	}

	for (i = 0; i < ancount; i++) {
		u8 rrbuf[10];
		const u8 *rr;
		u16 rtype, rclass, rdlen;
		unsigned int rdata_off;

		if (dns_decode_name(skb, dns_off, off, name_buf, sizeof(name_buf), &after) != 0)
			break;
		rr = skb_header_pointer(skb, after, sizeof(rrbuf), rrbuf);
		if (!rr)
			break;

		rtype  = read_be16(rr);
		rclass = read_be16(rr + 2);
		rdlen  = read_be16(rr + 8);
		rdata_off = after + 10;
		if (rdata_off + rdlen > skb->len)
			break;

		if (rclass == 1 && (query_blocked || is_blocked_domain(name_buf))) {
			if (rtype == 1 && rdlen == 4) {
				__be32 tmp4;
				const __be32 *p4 = skb_header_pointer(skb, rdata_off, 4, &tmp4);

				if (p4)
					add_blocked_ip4(*p4);
			}
#if IS_ENABLED(CONFIG_IPV6)
			else if (rtype == 28 && rdlen == 16) {
				struct in6_addr tmp6;
				const struct in6_addr *p6 = skb_header_pointer(skb, rdata_off, 16, &tmp6);

				if (p6)
					add_blocked_ip6(p6);
			}
#endif
		}
		off = rdata_off + rdlen;
	}
}

/* 5. TLS ClientHello SNI parser (catches HTTPS even if IP was cached pre-load) */
static bool parse_tls_sni(const struct sk_buff *skb,
			  unsigned int payload_off,
			  char *out,
			  unsigned int out_size)
{
	u8 recbuf[5], hsbuf[4], lenbuf[2], b1;
	const u8 *p;
	unsigned int rec_len, rec_end, pos, ext_len, ext_end;

	if (!out || out_size < 4 || payload_off >= skb->len)
		return false;

	p = skb_header_pointer(skb, payload_off, sizeof(recbuf), recbuf);
	if (!p || p[0] != 0x16 || p[1] != 0x03)
		return false;
	rec_len = read_be16(p + 3);
	rec_end = payload_off + 5 + rec_len;
	if (rec_end > skb->len)
		rec_end = skb->len;

	p = skb_header_pointer(skb, payload_off + 5, sizeof(hsbuf), hsbuf);
	if (!p || p[0] != 0x01)
		return false;

	pos = payload_off + 9 + 2 + 32; /* version (2) + random (32) */
	if (pos >= rec_end)
		return false;

	p = skb_header_pointer(skb, pos, 1, &b1);
	if (!p)
		return false;
	pos += 1 + *p; /* session ID */
	if (pos + 2 > rec_end)
		return false;

	p = skb_header_pointer(skb, pos, 2, lenbuf);
	if (!p)
		return false;
	pos += 2 + read_be16(p); /* cipher suites */
	if (pos >= rec_end)
		return false;

	p = skb_header_pointer(skb, pos, 1, &b1);
	if (!p)
		return false;
	pos += 1 + *p; /* compression methods */
	if (pos + 2 > rec_end)
		return false;

	p = skb_header_pointer(skb, pos, 2, lenbuf);
	if (!p)
		return false;
	ext_len = read_be16(p);
	pos += 2;
	ext_end = pos + ext_len;
	if (ext_end > rec_end)
		ext_end = rec_end;

	while (pos + 4 <= ext_end) {
		u8 ehbuf[4];
		const u8 *eh = skb_header_pointer(skb, pos, sizeof(ehbuf), ehbuf);
		u16 etype, elen;

		if (!eh)
			return false;
		etype = read_be16(eh);
		elen  = read_be16(eh + 2);
		pos += 4;
		if (pos + elen > ext_end)
			return false;

		if (etype == 0x0000) {
			u8 snbuf[5], hbuf[256];
			const u8 *sn, *hp;
			u16 nlen;
			unsigned int copy, i;

			if (elen < 5)
				return false;
			sn = skb_header_pointer(skb, pos, sizeof(snbuf), snbuf);
			if (!sn || sn[2] != 0)
				return false;
			nlen = read_be16(sn + 3);
			if (nlen == 0 || 5 + nlen > elen)
				return false;
			copy = (nlen < out_size - 2) ? nlen : (out_size - 2);
			if (copy > sizeof(hbuf))
				copy = sizeof(hbuf);
			hp = skb_header_pointer(skb, pos + 5, copy, hbuf);
			if (!hp)
				return false;
			out[0] = '.';
			for (i = 0; i < copy; i++) {
				unsigned char c = hp[i];

				out[i + 1] = (c >= 32 && c <= 126) ? tolower(c) : '.';
			}
			out[copy + 1] = '\0';
			return true;
		}
		pos += elen;
	}
	return false;
}

/* 6. Shared L4 outgoing check (DNS UDP/TCP 53 + TLS SNI TCP 443) */
static bool out_l4_blocked(const struct sk_buff *skb,
			   u8 proto,
			   unsigned int l4_off,
			   char *name_buf,
			   unsigned int name_size,
			   const char **reason_out,
			   bool *is_sni_out)
{
	if (proto == IPPROTO_UDP) {
		struct udphdr ubuf;
		const struct udphdr *uh = skb_header_pointer(skb, l4_off, sizeof(ubuf), &ubuf);

		if (uh && ntohs(uh->dest) == 53 &&
		    dns_query_blocked(skb, l4_off + sizeof(*uh), name_buf, name_size)) {
			*reason_out = "DNS-UDP";
			*is_sni_out = false;
			return true;
		}
	} else if (proto == IPPROTO_TCP) {
		struct tcphdr tbuf;
		const struct tcphdr *th = skb_header_pointer(skb, l4_off, sizeof(tbuf), &tbuf);
		unsigned int payload_off;

		if (!th || th->doff < 5)
			return false;
		payload_off = l4_off + th->doff * 4;

		if (ntohs(th->dest) == 53 &&
		    dns_query_blocked(skb, payload_off + 2, name_buf, name_size)) {
			*reason_out = "DNS-TCP";
			*is_sni_out = false;
			return true;
		}
		if (ntohs(th->dest) == 443 &&
		    parse_tls_sni(skb, payload_off, name_buf, name_size) &&
		    is_blocked_domain(name_buf)) {
			*reason_out = "TLS-SNI";
			*is_sni_out = true;
			return true;
		}
	}
	return false;
}

/* 7. Netfilter hooks */
static unsigned int study_nf_out_v4(void *priv,
				    struct sk_buff *skb,
				    const struct nf_hook_state *state)
{
	struct iphdr ibuf;
	const struct iphdr *iph;
	unsigned int l4_off;
	char name_buf[256];
	const char *reason = NULL;
	bool is_sni = false;

	if (!atomic_read(&blocking_enabled) || !skb)
		return NF_ACCEPT;

	iph = skb_header_pointer(skb, 0, sizeof(ibuf), &ibuf);
	if (!iph || iph->ihl < 5)
		return NF_ACCEPT;
	l4_off = iph->ihl * 4;

	if (is_blocked_ip4(iph->daddr)) {
		bool force_cnt = false;

		if (iph->protocol == IPPROTO_TCP) {
			struct tcphdr tbuf;
			const struct tcphdr *th = skb_header_pointer(skb, l4_off, sizeof(tbuf), &tbuf);

			if (th && th->syn && !th->ack)
				force_cnt = true;
		}
		count_ip_block(force_cnt);
		pr_info_ratelimited("[STUDY_NF] BLOCKED cached IPv4: %pI4 (Total blocked: %d)\n",
				    &iph->daddr, atomic_read(&blocked_count));
		return NF_DROP;
	}

	if (out_l4_blocked(skb, iph->protocol, l4_off,
			   name_buf, sizeof(name_buf), &reason, &is_sni)) {
		if (is_sni)
			add_blocked_ip4(iph->daddr);
		atomic_inc(&blocked_count);
		pr_info_ratelimited("[STUDY_NF] BLOCKED (%s): %s (Total blocked: %d)\n",
				    reason, name_buf, atomic_read(&blocked_count));
		return NF_DROP;
	}
	return NF_ACCEPT;
}

static unsigned int study_nf_in_v4(void *priv,
				   struct sk_buff *skb,
				   const struct nf_hook_state *state)
{
	struct iphdr ibuf;
	struct udphdr ubuf;
	const struct iphdr *iph;
	const struct udphdr *uh;
	unsigned int l4_off;

	if (!skb)
		return NF_ACCEPT;

	iph = skb_header_pointer(skb, 0, sizeof(ibuf), &ibuf);
	if (!iph || iph->ihl < 5 || iph->protocol != IPPROTO_UDP)
		return NF_ACCEPT;

	l4_off = iph->ihl * 4;
	uh = skb_header_pointer(skb, l4_off, sizeof(ubuf), &ubuf);
	if (uh && ntohs(uh->source) == 53)
		snoop_dns_response(skb, l4_off + sizeof(*uh));

	return NF_ACCEPT;
}

#if IS_ENABLED(CONFIG_IPV6)
static unsigned int study_nf_out_v6(void *priv,
				    struct sk_buff *skb,
				    const struct nf_hook_state *state)
{
	struct ipv6hdr i6buf;
	const struct ipv6hdr *ip6h;
	u8 nexthdr;
	__be16 frag_off = 0;
	int l4_off;
	char name_buf[256];
	const char *reason = NULL;
	bool is_sni = false;

	if (!atomic_read(&blocking_enabled) || !skb)
		return NF_ACCEPT;

	ip6h = skb_header_pointer(skb, 0, sizeof(i6buf), &i6buf);
	if (!ip6h)
		return NF_ACCEPT;

	nexthdr = ip6h->nexthdr;
	l4_off = ipv6_skip_exthdr(skb, sizeof(*ip6h), &nexthdr, &frag_off);
	if (l4_off < 0)
		return NF_ACCEPT;

	if (is_blocked_ip6(&ip6h->daddr)) {
		bool force_cnt = false;

		if (nexthdr == IPPROTO_TCP && !(frag_off & htons(0xFFF8))) {
			struct tcphdr tbuf;
			const struct tcphdr *th = skb_header_pointer(skb, l4_off, sizeof(tbuf), &tbuf);

			if (th && th->syn && !th->ack)
				force_cnt = true;
		}
		count_ip_block(force_cnt);
		pr_info_ratelimited("[STUDY_NF] BLOCKED cached IPv6: %pI6c (Total blocked: %d)\n",
				    &ip6h->daddr, atomic_read(&blocked_count));
		return NF_DROP;
	}

	if (!(frag_off & htons(0xFFF8)) &&
	    out_l4_blocked(skb, nexthdr, (unsigned int)l4_off,
			   name_buf, sizeof(name_buf), &reason, &is_sni)) {
		if (is_sni)
			add_blocked_ip6(&ip6h->daddr);
		atomic_inc(&blocked_count);
		pr_info_ratelimited("[STUDY_NF] BLOCKED (%s): %s (Total blocked: %d)\n",
				    reason, name_buf, atomic_read(&blocked_count));
		return NF_DROP;
	}
	return NF_ACCEPT;
}

static unsigned int study_nf_in_v6(void *priv,
				   struct sk_buff *skb,
				   const struct nf_hook_state *state)
{
	struct ipv6hdr i6buf;
	struct udphdr ubuf;
	const struct ipv6hdr *ip6h;
	const struct udphdr *uh;
	u8 nexthdr;
	__be16 frag_off = 0;
	int l4_off;

	if (!skb)
		return NF_ACCEPT;

	ip6h = skb_header_pointer(skb, 0, sizeof(i6buf), &i6buf);
	if (!ip6h)
		return NF_ACCEPT;

	nexthdr = ip6h->nexthdr;
	l4_off = ipv6_skip_exthdr(skb, sizeof(*ip6h), &nexthdr, &frag_off);
	if (l4_off < 0 || (frag_off & htons(0xFFF8)) || nexthdr != IPPROTO_UDP)
		return NF_ACCEPT;

	uh = skb_header_pointer(skb, l4_off, sizeof(ubuf), &ubuf);
	if (uh && ntohs(uh->source) == 53)
		snoop_dns_response(skb, l4_off + sizeof(*uh));

	return NF_ACCEPT;
}
#endif

static struct nf_hook_ops study_nf_ops[] = {
	{
		.hook     = study_nf_out_v4,
		.pf       = NFPROTO_IPV4,
		.hooknum  = NF_INET_LOCAL_OUT,
		.priority = NF_IP_PRI_FIRST,
	},
	{
		.hook     = study_nf_in_v4,
		.pf       = NFPROTO_IPV4,
		.hooknum  = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_FIRST,
	},
#if IS_ENABLED(CONFIG_IPV6)
	{
		.hook     = study_nf_out_v6,
		.pf       = NFPROTO_IPV6,
		.hooknum  = NF_INET_LOCAL_OUT,
		.priority = NF_IP6_PRI_FIRST,
	},
	{
		.hook     = study_nf_in_v6,
		.pf       = NFPROTO_IPV6,
		.hooknum  = NF_INET_LOCAL_IN,
		.priority = NF_IP6_PRI_FIRST,
	},
#endif
};

/* 8. Contract functions matching study_internal.h */
int study_netfilter_init(void)
{
	int ret = nf_register_net_hooks(&init_net, study_nf_ops, ARRAY_SIZE(study_nf_ops));

	if (ret) {
		pr_err("[STUDY_NF] Failed to register Netfilter hooks (%d)\n", ret);
		return ret;
	}
	pr_info("[STUDY_NF] DNS + cached IP (IPv4/IPv6) + TLS SNI hooks active.\n");
	return 0;
}

void study_netfilter_exit(void)
{
	nf_unregister_net_hooks(&init_net, study_nf_ops, ARRAY_SIZE(study_nf_ops));
	pr_info("[STUDY_NF] All hooks removed cleanly.\n");
}

void study_netfilter_set_active(int active)
{
	atomic_set(&blocking_enabled, active ? 1 : 0);
	pr_info("[STUDY_NF] Blocking is now %s\n", active ? "ON" : "OFF");
}

int study_netfilter_get_blocked_count(void)
{
	return atomic_read(&blocked_count);
}

void study_netfilter_reset_count(void)
{
	atomic_set(&blocked_count, 0);
}
