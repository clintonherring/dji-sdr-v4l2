/* Userspace check of the UVC payload reassembly used by the kernel driver. */

#include <stdio.h>
#include <string.h>

#include "../src/dji_sdr_parse.h"

static int frames;
static uint8_t last[256];
static size_t last_len;

static void on_frame(void *ctx, const uint8_t *data, size_t len)
{
	(void)ctx;
	frames++;
	if (len > sizeof(last))
		len = sizeof(last);
	memcpy(last, data, len);
	last_len = len;
}

static int fail(const char *msg)
{
	fprintf(stderr, "FAIL %s\n", msg);
	return 1;
}

int main(void)
{
	struct dji_sdr_parser p;
	uint8_t sync[2] = { 0x01, 0x00 };
	uint8_t first[64];
	uint8_t lastpkt[5] = { 0xaa, 0xbb, 0xcc, 0xdd, 0xee };

	memset(first, 0, sizeof(first));
	first[0] = 2;
	first[1] = 0x82; /* EOH | EOF */
	first[2] = 0x00;
	first[3] = 0x00;
	first[4] = 0x01;
	first[5] = 0x67;

	dji_sdr_parser_init(&p);

	if (dji_sdr_parser_push(&p, sync, sizeof(sync), on_frame, NULL))
		return fail("sync");
	if (frames != 0)
		return fail("frame before payload");

	if (dji_sdr_parser_push(&p, first, sizeof(first), on_frame, NULL))
		return fail("first");
	if (frames != 0)
		return fail("frame before short packet");

	if (dji_sdr_parser_push(&p, lastpkt, sizeof(lastpkt), on_frame, NULL))
		return fail("last");
	if (frames != 1)
		return fail("expected one frame");
	if (last_len != 67)
		return fail("frame length");
	if (memcmp(last, first + 2, 62) != 0 || memcmp(last + 62, lastpkt, 5) != 0)
		return fail("frame bytes");

	dji_sdr_parser_free(&p);
	printf("ok\n");
	return 0;
}
