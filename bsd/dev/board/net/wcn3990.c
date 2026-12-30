/*
 * sm6225: the phone's radio (WCN3990 family), whose firmware runs on the modem processor
 * (iokit/Kernel/arm/TopazModem.cpp, the driver that ran under iOS 16), behind en0 and Darwin's Wi-Fi
 * side (net.c, sta.c, apple80211.c). Boot-args modem=1 wifi=1. en0 is made at once, link down, for
 * configd and wifid look once; the station is given to sta.c when the modem has the radio up.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/board/net.h>
#include <sys/board/sta.h>
#include <sys/board/storage.h>

#pragma clang diagnostic ignored "-Wmissing-prototypes"
#pragma clang diagnostic ignored "-Wmissing-variable-declarations"

extern void topaz_modem_init(void);
extern int topaz_modem_stats(char *text, size_t length);

/* ---- what the modem's driver asks of the rest of the kernel */

int
sweet_ufs_read_part(const char *name, uint64_t offset, void *to, uint64_t length)
{
	int error = darwin_ufs_read_partition(name, offset, to, length, NULL);

	return error == ENXIO ? EAGAIN : error;         /* (the storage is not there yet) */
}

/* The parts of that driver that are not used here yet: the audio DSP, mobile data */
int      sweet_spmi_init(void) { return ENXIO; }
int      sweet_spmi_read_any(__unused unsigned sid, __unused unsigned address, __unused uint8_t *to) { return ENXIO; }

/* TopazModem.cpp's station */
struct topaz_wlan_bss {
	uint8_t bssid[6];
	uint8_t ssid[32], ssid_length;
	uint16_t frequency;
	int16_t rssi;
	uint16_t beacon_interval, capability;
	uint32_t age_ms;
	uint16_t elements_length;
	uint8_t elements[768];
};
extern void (*topaz_wlan_ready_hook)(void);
extern void (*topaz_wlan_rx_hook)(const uint8_t *frame, size_t length);
extern void (*topaz_wlan_link_hook)(bool up);
extern bool topaz_wlan_ready(void);
extern int topaz_wlan_scan(void);
extern bool topaz_wlan_heard(unsigned index, struct topaz_wlan_bss *bss);
extern void topaz_wlan_address(uint8_t address[6]);
extern int topaz_wlan_join(const uint8_t *ssid, unsigned ssid_len, const uint8_t *bssid, const uint8_t *pass,
    unsigned pass_len);
extern int topaz_wlan_join_pmk(const uint8_t *ssid, unsigned ssid_len, const uint8_t *bssid, const uint8_t pmk[32]);
extern int topaz_wlan_leave(void);
extern bool topaz_wlan_joined(void);
extern bool topaz_wlan_transmit(const uint8_t *frame, size_t length);

static uint8_t wlan_frame[DARWIN_NET_FRAME_MAX];     /* under darwin_net.c's transmit lock */
static volatile bool wlan_joining, wlan_leaving;
static volatile int wlan_error;
static struct darwin_sta_bss wlan_bss;                /* the network joined or being joined */

static void
bss_from(const struct topaz_wlan_bss *t, struct darwin_sta_bss *b)
{
	bzero(b, sizeof(*b));
	memcpy(b->bssid, t->bssid, 6);
	memcpy(b->ssid, t->ssid, sizeof(b->ssid));
	b->ssid_length = t->ssid_length;
	b->frequency = t->frequency;
	b->rssi = t->rssi;
	b->beacon_interval = t->beacon_interval;
	b->capability = t->capability;
	b->age_ms = t->age_ms;
	b->elements_length = t->elements_length;
	memcpy(b->elements, t->elements, t->elements_length);
}

/* ---- the link behind en0 */

static bool
wlan_transmit(mbuf_t packet, size_t length)
{
	if (length > sizeof(wlan_frame) || mbuf_copydata(packet, 0, length, wlan_frame) != 0) {
		return false;
	}
	return topaz_wlan_transmit(wlan_frame, length);
}

static struct darwin_net_link wlan_link = {
	.name = "the phone's radio (WCN3988)",
	.wireless = true,
	.up = false,
	.transmit = wlan_transmit,
};

static void
wlan_rx(const uint8_t *frame, size_t length)
{
	darwin_net_input(frame, length);
}

static void
wlan_link_changed(bool up)
{
	darwin_net_link_state(up);
	if (!up && !wlan_leaving && !wlan_joining) {
		darwin_sta_lost(ENETDOWN);            /* the access point let us go */
	}
}

/* ---- the station operations (sys/darwin_sta.h) */

static int
op_power(bool on)
{
	if (!on) {
		wlan_leaving = true;
		(void)topaz_wlan_leave();
		return 0;
	}
	return topaz_wlan_ready() ? 0 : ENXIO;          /* the radio is up while the modem is: nothing to switch on */
}

static int
op_scan(__unused const struct darwin_sta_scan *what)
{
	return topaz_wlan_scan();                       /* every channel, the station's own way */
}

static void
op_heard(void (*each)(const struct darwin_sta_bss *bss, void *context), void *context)
{
	static struct topaz_wlan_bss t;
	static struct darwin_sta_bss b;

	for (unsigned i = 0; topaz_wlan_heard(i, &t); i++) {
		bss_from(&t, &b);
		each(&b, context);
	}
}

static int
op_join(const struct darwin_sta_join *what)
{
	static struct topaz_wlan_bss t;
	static const uint8_t none[6];
	const uint8_t *bssid = memcmp(what->bssid, none, 6) != 0 ? what->bssid : NULL;
	int error;

	bzero(&wlan_bss, sizeof(wlan_bss));
	memcpy(wlan_bss.ssid, what->ssid, what->ssid_length);
	wlan_bss.ssid_length = what->ssid_length;
	for (unsigned i = 0; topaz_wlan_heard(i, &t); i++) {
		if (t.ssid_length == what->ssid_length && memcmp(t.ssid, what->ssid, what->ssid_length) == 0 &&
		    (bssid == NULL || memcmp(t.bssid, bssid, 6) == 0)) {
			bss_from(&t, &wlan_bss);
			break;
		}
	}
	wlan_joining = true;
	wlan_leaving = false;
	if (what->security == DARWIN_STA_OPEN) {
		error = topaz_wlan_join(what->ssid, what->ssid_length, bssid, NULL, 0);
	} else if (what->passphrase_length != 0) {
		error = topaz_wlan_join(what->ssid, what->ssid_length, bssid, what->passphrase, what->passphrase_length);
	} else {
		error = topaz_wlan_join_pmk(what->ssid, what->ssid_length, bssid, what->pmk);
	}
	wlan_joining = false;
	wlan_error = error;
	return error;
}

static int
op_leave(void)
{
	wlan_leaving = true;
	(void)topaz_wlan_leave();
	for (int i = 0; i < 30 && topaz_wlan_joined(); i++) {
		delay_for_interval(100, NSEC_PER_MSEC);
	}
	return 0;
}

static void
op_state(struct darwin_sta_state *state)
{
	bzero(state, sizeof(*state));
	state->phase = !topaz_wlan_ready() ? DARWIN_STA_OFF : topaz_wlan_joined() ? DARWIN_STA_JOINED :
	    wlan_joining ? DARWIN_STA_JOINING : DARWIN_STA_IDLE;
	state->bss = wlan_bss;
	state->last_error = wlan_error;
}

/* what WCN3988 tunes to here: 2.4 GHz 1-13, 5 GHz UNII-1..3 (52-144 with radar care) */
static unsigned
op_channels(struct darwin_sta_channel *channels, unsigned most)
{
	static const uint16_t five[] = { 5180, 5200, 5220, 5240, 5260, 5280, 5300, 5320, 5500, 5520, 5540, 5560, 5580,
		                         5600, 5620, 5640, 5660, 5680, 5700, 5720, 5745, 5765, 5785, 5805, 5825 };
	unsigned n = 0;

	for (unsigned i = 0; i < 13 && n < most; i++, n++) {
		channels[n].frequency = (uint16_t)(2412 + 5 * i);
		channels[n].flags = 0;
	}
	for (unsigned i = 0; i < sizeof(five) / sizeof(five[0]) && n < most; i++, n++) {
		channels[n].frequency = five[i];
		channels[n].flags = five[i] >= 5260 && five[i] <= 5720 ?
		    DARWIN_STA_CHANNEL_PASSIVE | DARWIN_STA_CHANNEL_RADAR : 0;
	}
	return n;
}

static struct darwin_sta_ops wlan_ops = {
	.power = op_power,
	.scan = op_scan,
	.heard = op_heard,
	.join = op_join,
	.leave = op_leave,
	.state = op_state,
	.channels = op_channels,
};

/* the modem thread, once the radio is up */
static void
wlan_ready(void)
{
	printf("wlan: the radio is up: iOS's Wi-Fi side can scan and join\n");
	darwin_sta_attach(&wlan_ops);
}


/* darwin_drivers_init(), after the network stack's start */
void
darwin_wcn3990_init(void)
{
	uint32_t on = 0;

	if (!PE_parse_boot_argn("modem", &on, sizeof(on)) || on == 0) {
		return;
	}
	topaz_modem_init();
	on = 0;
	if (!PE_parse_boot_argn("wifi", &on, sizeof(on)) || on == 0) {
		return;
	}
	topaz_wlan_address(wlan_link.address);
	memcpy(wlan_ops.address, wlan_link.address, 6);
	topaz_wlan_rx_hook = wlan_rx;
	topaz_wlan_link_hook = wlan_link_changed;
	topaz_wlan_ready_hook = wlan_ready;
	if (!darwin_net_attach(&wlan_link)) {
		printf("wlan: en0 could not be made\n");
		return;
	}
	if (topaz_wlan_ready()) {
		wlan_ready();                           /* (the radio was quicker) */
	}
}


/* kern.ddr_khz: the memory's clock as measured (0: it cannot be read); written, a vote for that much */
extern int topaz_ddr_vote(uint32_t khz);
extern uint32_t topaz_ddr_khz(void);

static int
sysctl_ddr_khz SYSCTL_HANDLER_ARGS
{
	int khz = (int)topaz_ddr_khz(), changed = 0;
	const int error = sysctl_io_number(req, khz, sizeof(khz), &khz, &changed);

	(void)oidp; (void)arg1; (void)arg2;
	if (error == 0 && changed && khz > 0) {
		return topaz_ddr_vote((uint32_t)khz) == 0 ? 0 : EIO;
	}
	return error;
}
SYSCTL_PROC(_kern, OID_AUTO, ddr_khz, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_ddr_khz, "I", "");

/* kern.wifi_deaf: the access point joined is not heard for so many milliseconds (to try what happens when a link dies) */
extern volatile uint32_t topaz_wlan_deaf_ms;
SYSCTL_UINT(_kern, OID_AUTO, wifi_deaf, CTLFLAG_RW | CTLFLAG_LOCKED, __DEVOLATILE(uint32_t *, &topaz_wlan_deaf_ms), 0, "");

/* one vote to the RPM: { set, type, id, key, value } (to find out which one resets the phone, with the system up to tell) */
extern int topaz_rpm_vote(uint32_t set, uint32_t type, uint32_t id, uint32_t key, uint32_t value);
static int
sysctl_rpm_vote SYSCTL_HANDLER_ARGS
{
	uint32_t in[5];

	(void)oidp; (void)arg1; (void)arg2;
	if (req->newptr == USER_ADDR_NULL || req->newlen != sizeof(in)) {
		return EINVAL;
	}
	int error = SYSCTL_IN(req, in, sizeof(in));
	if (error == 0) {
		const int r = topaz_rpm_vote(in[0], in[1], in[2], in[3], in[4]);
		printf("rpm: vote set %u type %08x id %u key %08x value %u: %d\n", in[0], in[1], in[2], in[3], in[4], r);
		error = r == 0 ? 0 : EIO;
	}
	return error;
}
SYSCTL_PROC(_kern, OID_AUTO, rpm_vote, CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_LOCKED, 0, 0, sysctl_rpm_vote, "", "");
