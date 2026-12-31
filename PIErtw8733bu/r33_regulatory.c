/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#include <errno.h>
#include "r33_regulatory.h"
struct r33_domain { char country[2]; uint16_t channels,transmit; int8_t ceiling[14]; };
#include "r33_regulatory_data.h"

static int
mask(const char code[2], uint16_t *out)
{
	size_t lo = 0, hi = sizeof(r33_domains)/sizeof(r33_domains[0]);
	if (code == NULL || out == NULL) return EINVAL;
	while (lo < hi) {
		size_t at = lo+(hi-lo)/2;
		int order = (unsigned char)code[0]-(unsigned char)r33_domains[at].country[0];
		if (order == 0) order = (unsigned char)code[1]-(unsigned char)r33_domains[at].country[1];
		if (order < 0) hi = at;
		else if (order > 0) lo = at+1;
		else { *out = r33_domains[at].channels; return 0; }
	}
	return EINVAL;
}

int
r33_country_decode(const uint8_t raw[2], char out[2])
{
	uint16_t present;
	if (raw == NULL || out == NULL) return EINVAL;
	if ((raw[0] == 255 && raw[1] == 255) || (raw[0] == 0 && raw[1] == 0) ||
	    (raw[0] == '0' && raw[1] == '0')) {
		out[0] = out[1] = '0';
		return 0;
	}
	char code[2] = {(char)raw[0],(char)raw[1]};
	if (mask(code,&present) != 0 || present == 0) return EINVAL;
	out[0] = code[0]; out[1] = code[1];
	return 0;
}

int
r33_domain_channels(const char country[2], const char factory[2], uint16_t out[14], size_t *count)
{
	uint16_t requested, board;
	if (out == NULL || count == NULL || mask(country,&requested) != 0 || mask(factory,&board) != 0)
		return EINVAL;
	uint16_t allowed = requested & board;
	size_t kept = 0;
	for (unsigned channel = 1; channel <= 13; ++channel) {
		uint16_t frequency = (uint16_t)(2407+channel*5);
		int ceiling;
		if ((allowed & (1U << (channel-1))) != 0 &&
		    r33_domain_transmit(country,factory,frequency,&ceiling) == 0)
			out[kept++] = frequency;
	}
	*count = kept;
	return kept != 0 ? 0 : ENOTSUP;
}

int
r33_domain_permits(const char country[2], const char factory[2], uint16_t frequency)
{
	uint16_t channels[14];
	size_t count;
	int error = r33_domain_channels(country,factory,channels,&count);
	if (error != 0) return error;
	for (size_t at = 0; at < count; ++at)
		if (frequency == channels[at]) return 0;
	return ENOTSUP;
}

int
r33_domain_transmit(const char country[2],const char factory[2],uint16_t frequency,int *ceiling)
{
	if (country == NULL || factory == NULL || ceiling == NULL || frequency<2412 || frequency>2472 ||
	    (frequency-2412)%5 != 0) return ENOTSUP;
	unsigned channel = (frequency-2412)/5;
	int found = 0,value = 127;
	for (size_t i = 0; i < sizeof(r33_domains)/sizeof(r33_domains[0]); ++i) {
		const struct r33_domain *d = &r33_domains[i];
		if ((d->country[0] == country[0] && d->country[1] == country[1]) ||
		    (d->country[0] == factory[0] && d->country[1] == factory[1])) {
			if ((d->transmit & (1U << channel)) == 0) return ENOTSUP;
			if (d->ceiling[channel] < value) value = d->ceiling[channel];
			found |= d->country[0] == country[0] && d->country[1] == country[1] ? 1 : 0;
			found |= d->country[0] == factory[0] && d->country[1] == factory[1] ? 2 : 0;
		}
	}
	if (found != 3) return ENOTSUP;
	*ceiling = value;
	return 0;
}
