// SPDX-License-Identifier: GPL-2.0
/*
 * Reassemble DJI SDR UVC bulk payloads into H.264 frames.
 * The receiver uses 64-byte packets. A payload starts with a header on its
 * first packet and ends on a short packet.
 */

#ifdef __KERNEL__
#include <linux/slab.h>
#include <linux/string.h>
#else
#include <stdlib.h>
#include <string.h>
#endif

#include "dji_sdr_parse.h"

static const uint8_t sps3[4] = { 0x00, 0x00, 0x01, 0x67 };
static const uint8_t sps4[5] = { 0x00, 0x00, 0x00, 0x01, 0x67 };

static void dji_free(void *p)
{
#ifdef __KERNEL__
	kfree(p);
#else
	free(p);
#endif
}

static int dji_grow(uint8_t **buf, size_t *cap, size_t need)
{
	size_t next;
	uint8_t *grown;

	if (need <= *cap)
		return 0;
	if (need > DJI_SDR_MAX_FRAME)
		return -1;
	next = *cap ? *cap : 4096;
	while (next < need) {
		if (next > DJI_SDR_MAX_FRAME / 2)
			return -1;
		next *= 2;
	}
#ifdef __KERNEL__
	grown = krealloc(*buf, next, GFP_ATOMIC);
#else
	grown = realloc(*buf, next);
#endif
	if (!grown)
		return -1;
	*buf = grown;
	*cap = next;
	return 0;
}

static int dji_append(uint8_t **buf, size_t *len, size_t *cap,
		      const uint8_t *src, size_t n)
{
	if (n == 0)
		return 0;
	if (*len + n < *len)
		return -1;
	if (dji_grow(buf, cap, *len + n))
		return -1;
	memcpy(*buf + *len, src, n);
	*len += n;
	return 0;
}

static int dji_contains(const uint8_t *hay, size_t n, const uint8_t *needle,
			size_t m)
{
	size_t i;

	if (m == 0 || m > n)
		return 0;
	for (i = 0; i + m <= n; i++) {
		if (memcmp(hay + i, needle, m) == 0)
			return 1;
	}
	return 0;
}

static void dji_clear_payload(struct dji_sdr_parser *p)
{
	p->payload_len = 0;
	p->in_payload = 0;
}

void dji_sdr_parser_init(struct dji_sdr_parser *p)
{
	memset(p, 0, sizeof(*p));
}

void dji_sdr_parser_free(struct dji_sdr_parser *p)
{
	dji_free(p->frame);
	dji_free(p->payload);
	memset(p, 0, sizeof(*p));
}

void dji_sdr_parser_reset(struct dji_sdr_parser *p)
{
	p->frame_len = 0;
	p->payload_len = 0;
	p->synced = 0;
	p->in_payload = 0;
	p->payload_eof = 0;
	p->payload_error = 0;
	p->saw_sps = 0;
}

static void dji_emit_if_ready(struct dji_sdr_parser *p, dji_sdr_frame_fn emit,
			      void *ctx)
{
	if (!p->payload_eof || p->frame_len == 0)
		return;
	if (!p->saw_sps) {
		p->saw_sps = dji_contains(p->frame, p->frame_len, sps3, sizeof(sps3)) ||
			     dji_contains(p->frame, p->frame_len, sps4, sizeof(sps4));
	}
	if (p->saw_sps && emit)
		emit(ctx, p->frame, p->frame_len);
	p->frame_len = 0;
}

int dji_sdr_parser_push(struct dji_sdr_parser *p, const uint8_t *data, int len,
			dji_sdr_frame_fn emit, void *ctx)
{
	int offset = 0;

	if (len < 0)
		return -1;

	while (offset < len) {
		int remaining = len - offset;
		int chunk_len = remaining < DJI_SDR_MAX_PACKET ? remaining : DJI_SDR_MAX_PACKET;
		const uint8_t *chunk = data + offset;
		int short_pkt = chunk_len < DJI_SDR_MAX_PACKET;

		if (short_pkt)
			p->shorts++;

		if (!p->synced) {
			if (short_pkt)
				p->synced = 1;
			offset += chunk_len;
			continue;
		}

		if (!p->in_payload) {
			unsigned int header_len;
			unsigned int flags;

			if (chunk_len < 2) {
				p->synced = 0;
				offset += chunk_len;
				continue;
			}
			header_len = chunk[0];
			flags = chunk[1];
			if (header_len < 2 || header_len > (unsigned int)chunk_len ||
			    (flags & 0x80u) == 0) {
				p->synced = 0;
				dji_clear_payload(p);
				offset += chunk_len;
				continue;
			}
			p->in_payload = 1;
			p->payload_eof = (flags & 0x02u) != 0;
			p->payload_error = (flags & 0x40u) != 0;
			p->payload_len = 0;
			if (dji_append(&p->payload, &p->payload_len, &p->payload_cap,
				       chunk + header_len, (size_t)chunk_len - header_len)) {
				p->errors++;
				p->synced = 0;
				dji_clear_payload(p);
				offset += chunk_len;
				continue;
			}
		} else if (dji_append(&p->payload, &p->payload_len, &p->payload_cap,
				      chunk, (size_t)chunk_len)) {
			p->errors++;
			p->synced = 0;
			dji_clear_payload(p);
			p->frame_len = 0;
			offset += chunk_len;
			continue;
		}

		if (short_pkt) {
			p->in_payload = 0;
			if (!p->payload_error) {
				if (dji_append(&p->frame, &p->frame_len, &p->frame_cap,
					       p->payload, p->payload_len)) {
					p->errors++;
					p->synced = 0;
					p->frame_len = 0;
					p->payload_len = 0;
					offset += chunk_len;
					continue;
				}
			}
			dji_emit_if_ready(p, emit, ctx);
			p->payload_len = 0;
		}
		offset += chunk_len;
	}
	return 0;
}
