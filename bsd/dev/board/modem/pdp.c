/*
 * pdp_ip0 .. pdp_ip3: the modem's data sessions as Darwin's own kind of cellular interfaces.
 *
 * On an iPhone the baseband's driver makes the pdp_ip interfaces; user space (CommCenter, configd, the "cellular data"
 * switches, the per-app rules) knows them by name and by type. pdp_ipN carries the raw IP packets of QMAP mux N + 1 between
 * the stack and the IPA (iokit/Kernel/arm/TopazModem.cpp): no link layer, point to point, IPv4 and IPv6. Addresses,
 * routes and DNS are user space's business.
 */
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <net/bpf.h>
#include <net/dlil.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <net/kpi_protocol.h>
#include <netinet/in.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/sockio.h>
#include <sys/systm.h>

#define PDP_UNITS       4               /* internet; and what a carrier has an access point of its own for (MMS ...) */
#define PDP_MTU         1500

int  topaz_ipa_send(const uint8_t *packet, uint32_t length, uint8_t mux);
void sweet_pdp_create(void);
void sweet_pdp_input(uint8_t mux, const uint8_t *packet, uint32_t length);

static ifnet_t pdp_ifps[PDP_UNITS];

static errno_t
pdp_output(ifnet_t ifp, mbuf_t packet)
{
	uint8_t bytes[PDP_MTU];
	size_t length = mbuf_pkthdr_len(packet);
	bool sent = false;

	if (length >= 20 && length <= sizeof(bytes) && mbuf_copydata(packet, 0, length, bytes) == 0) {
		bpf_tap_out(ifp, DLT_RAW, packet, NULL, 0);
		sent = topaz_ipa_send(bytes, (uint32_t)length, (uint8_t)(ifnet_unit(ifp) + 1)) == 0;
	}
	if (sent) {
		ifnet_stat_increment_out(ifp, 1, (uint32_t)length, 0);
	} else {
		ifnet_stat_increment_out(ifp, 0, 0, 1);
	}
	mbuf_freem(packet);
	return 0;
}

/* One IP packet from the modem, from the modem's thread. */
void
sweet_pdp_input(uint8_t mux, const uint8_t *bytes, uint32_t length)
{
	ifnet_t ifp = mux >= 1 && mux <= PDP_UNITS ? pdp_ifps[mux - 1] : NULL;
	struct ifnet_stat_increment_param stats = { .packets_in = 1, .bytes_in = length };
	unsigned int chunks = 1;
	mbuf_t packet = NULL;

	if (ifp == NULL || length < 20 || length > PDP_MTU || (bytes[0] >> 4 != 4 && bytes[0] >> 4 != 6)) {
		return;
	}
	if (mbuf_allocpacket(MBUF_DONTWAIT, length, &chunks, &packet) != 0) {
		return;
	}
	if (mbuf_copyback(packet, 0, length, bytes, MBUF_DONTWAIT) != 0) {
		mbuf_freem(packet);
		return;
	}
	mbuf_pkthdr_setrcvif(packet, ifp);
	mbuf_pkthdr_setheader(packet, mbuf_data(packet));
	bpf_tap_in(ifp, DLT_RAW, packet, NULL, 0);
	ifnet_input(ifp, packet, &stats);
}

static errno_t
pdp_demux(__unused ifnet_t ifp, mbuf_t packet, __unused char *header, protocol_family_t *protocol)
{
	*protocol = *(const uint8_t *)mbuf_data(packet) >> 4 == 6 ? PF_INET6 : PF_INET;
	return 0;
}

static errno_t
pdp_add_proto(__unused ifnet_t ifp, protocol_family_t protocol, __unused const struct ifnet_demux_desc *descriptions,
    __unused u_int32_t count)
{
	return protocol == PF_INET || protocol == PF_INET6 ? 0 : ENOPROTOOPT;
}

static errno_t
pdp_del_proto(__unused ifnet_t ifp, __unused protocol_family_t protocol)
{
	return 0;
}

static errno_t
pdp_proto_input(__unused ifnet_t ifp, protocol_family_t protocol, mbuf_t packet, __unused char *header)
{
	if (proto_input(protocol, packet) != 0) {
		mbuf_freem(packet);
	}
	return 0;
}

static errno_t
pdp_attach_proto(ifnet_t ifp, protocol_family_t protocol)
{
	struct ifnet_attach_proto_param param = { .input = pdp_proto_input };
	errno_t error = ifnet_attach_protocol(ifp, protocol, &param);

	return error == EEXIST ? 0 : error;
}

static errno_t
pdp_ioctl(ifnet_t ifp, u_long command, void *data)
{
	struct ifreq *request = data;

	switch (command) {
	case SIOCSIFADDR:
		return ifnet_set_flags(ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
	case SIOCSIFFLAGS:
		return ifnet_set_flags(ifp, (ifnet_flags(ifp) & IFF_UP) ? IFF_RUNNING : 0, IFF_RUNNING);
	case SIOCSIFMTU:
		return request->ifr_mtu > PDP_MTU || request->ifr_mtu < 576 ? EINVAL : ifnet_set_mtu(ifp, (uint32_t)request->ifr_mtu);
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		return 0;
	default:
		return EOPNOTSUPP;
	}
}

static void
pdp_make(uint32_t unit)
{
	char uniqueid[] = { 'd', 'a', 'r', 'w', 'i', 'n', '-', 'p', 'd', 'p', (char)('0' + unit), 0 };
	struct ifnet_init_eparams init = {
		.ver = IFNET_INIT_CURRENT_VERSION,
		.len = sizeof(init),
		.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO,
		.uniqueid = uniqueid,
		.uniqueid_len = sizeof(uniqueid) - 1,
		.name = "pdp_ip",
		.unit = unit,
		.family = IFNET_FAMILY_CELLULAR,
		.type = IFT_CELLULAR,
		.output = pdp_output,
		.demux = pdp_demux,
		.add_proto = pdp_add_proto,
		.del_proto = pdp_del_proto,
		.ioctl = pdp_ioctl,
	};
	ifnet_t ifp = NULL;
	errno_t error;

	error = ifnet_allocate_extended(&init, &ifp);
	if (error != 0) {
		printf("pdp: pdp_ip%u cannot be made: error %d\n", unit, error);
		return;
	}
	ifnet_set_addrlen(ifp, 0);
	ifnet_set_hdrlen(ifp, 0);
	ifnet_set_mtu(ifp, PDP_MTU);
	ifnet_set_baudrate(ifp, 100 * 1000 * 1000);
	ifnet_set_flags(ifp, IFF_POINTOPOINT | IFF_MULTICAST, 0xffff);
	ifnet_set_offload(ifp, 0);
	error = ifnet_attach(ifp, NULL);
	if (error != 0) {
		printf("pdp: pdp_ip%u cannot be attached: error %d\n", unit, error);
		ifnet_release(ifp);
		return;
	}
	bpfattach(ifp, DLT_RAW, 0);
	pdp_ifps[unit] = ifp;
}

void
sweet_pdp_create(void)
{
	/* An address on an interface brings its protocol with it; without one attached nothing can be sent (ENXIO). */
	proto_register_plumber(PF_INET, IFNET_FAMILY_CELLULAR, pdp_attach_proto, NULL);
	proto_register_plumber(PF_INET6, IFNET_FAMILY_CELLULAR, pdp_attach_proto, NULL);
	for (uint32_t unit = 0; unit < PDP_UNITS; unit++) {
		if (pdp_ifps[unit] == NULL) {
			pdp_make(unit);
		}
	}
	printf("pdp: pdp_ip0 to pdp_ip%u are there\n", PDP_UNITS - 1);
}
