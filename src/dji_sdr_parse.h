/* SPDX-License-Identifier: GPL-2.0 */
#ifndef DJI_SDR_PARSE_H
#define DJI_SDR_PARSE_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

#define DJI_SDR_MAX_PACKET 64
#define DJI_SDR_MAX_FRAME (8u * 1024u * 1024u)

struct dji_sdr_parser {
	uint8_t *frame;
	size_t frame_len;
	size_t frame_cap;
	uint8_t *payload;
	size_t payload_len;
	size_t payload_cap;
	int synced;
	int in_payload;
	int payload_eof;
	int payload_error;
	int saw_sps;
	unsigned int errors;
	unsigned int shorts;
};

typedef void (*dji_sdr_frame_fn)(void *ctx, const uint8_t *data, size_t len);

void dji_sdr_parser_init(struct dji_sdr_parser *p);
void dji_sdr_parser_free(struct dji_sdr_parser *p);
void dji_sdr_parser_reset(struct dji_sdr_parser *p);
int dji_sdr_parser_push(struct dji_sdr_parser *p, const uint8_t *data, int len,
			dji_sdr_frame_fn emit, void *ctx);

#endif
