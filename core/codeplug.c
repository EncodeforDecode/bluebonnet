/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
#include <string.h>
#include "codeplug.h"
#include "hal.h"
#include "util.h"

static cp_header_t hdr;
static bool from_store;
static uint32_t sites_off;          /* of the first site record */
static uint16_t n_sites;

static bool raw_read(uint32_t off, void *buf, uint32_t n)
{
    if (from_store) return hal_store_read(off, buf, n);
    if (off + n > cp_builtin_len) return false;
    memcpy(buf, cp_builtin + off, n);
    return true;
}

static bool validate(void)
{
    uint16_t sites = 0;
    n_sites = 0;
    if (!raw_read(0, &hdr, sizeof hdr)) return false;
    if (hdr.magic != CP_MAGIC || hdr.version != CP_VERSION) return false;
    uint32_t want = sizeof hdr + hdr.n_zones * sizeof(cp_zone_t) + hdr.n_chans * sizeof(cp_chan_t) + hdr.n_systems * sizeof(cp_system_t);
    if (hdr.length < want || hdr.length > CP_MAX_LEN || !hdr.n_zones || !hdr.n_chans) return false;
    if (hdr.length != want) {                               /* what follows the systems must be a site table, whole */
        struct __attribute__((packed)) { uint32_t magic; uint16_t count, size; } st;
        if (hdr.length - want < sizeof st || !raw_read(want, &st, sizeof st)) return false;
        if (st.magic != CP_SITE_MAGIC || st.size != sizeof(cp_site_t)) return false;
        if (hdr.length - want != sizeof st + (uint32_t)st.count * sizeof(cp_site_t)) return false;
        sites = st.count;
    }
    uint8_t buf[64];
    uint32_t crc = 0;
    for (uint32_t off = sizeof hdr; off < hdr.length; ) {
        uint32_t n = hdr.length - off < sizeof buf ? hdr.length - off : sizeof buf;
        if (!raw_read(off, buf, n)) return false;
        crc = crc32_update(crc, buf, n);
        off += n;
    }
    hdr.alias[CP_NAME - 1] = 0;
    if (crc != hdr.crc) return false;
    n_sites = sites;
    sites_off = want + 8;
    return true;
}

bool cp_load(void)
{
    from_store = true;
    if (validate()) return true;
    from_store = false;
    validate();                     /* the built-in is checked by the build */
    return false;
}

bool cp_from_store(void) { return from_store; }
bool cp_read(uint32_t off, void *buf, uint32_t n) { return off <= hdr.length && n <= hdr.length - off && raw_read(off, buf, n); }
const cp_header_t *cp_header(void) { return &hdr; }

bool cp_zone(int zone, cp_zone_t *out)
{
    if (zone < 0 || zone >= hdr.n_zones) return false;
    if (!raw_read(sizeof hdr + (uint32_t)zone * sizeof *out, out, sizeof *out)) return false;
    out->name[CP_NAME - 1] = 0;
    return out->count && out->first + out->count <= hdr.n_chans;
}

bool cp_system(int index, cp_system_t *out)
{
    if (index < 0 || index >= hdr.n_systems) return false;
    uint32_t off = sizeof hdr + hdr.n_zones * sizeof(cp_zone_t) + hdr.n_chans * sizeof(cp_chan_t) + (uint32_t)index * sizeof *out;
    if (!raw_read(off, out, sizeof *out)) return false;
    out->name[CP_NAME - 1] = 0;
    if (out->n_cc > CP_MAX_CC) out->n_cc = CP_MAX_CC;
    return true;
}

int cp_n_sites(void) { return n_sites; }

bool cp_site(int index, cp_site_t *out)
{
    if (index < 0 || index >= n_sites) return false;
    if (!raw_read(sites_off + (uint32_t)index * sizeof *out, out, sizeof *out)) return false;
    out->name[CP_NAME - 1] = 0;
    if (out->n_cc > CP_SITE_CC) out->n_cc = CP_SITE_CC;
    return true;
}

bool cp_chan_at(int index, cp_chan_t *out)
{
    if (index < 0 || index >= hdr.n_chans) return false;
    uint32_t off = sizeof hdr + hdr.n_zones * sizeof(cp_zone_t) + (uint32_t)index * sizeof *out;
    if (!raw_read(off, out, sizeof *out)) return false;
    out->name[CP_NAME - 1] = 0;
    return true;
}

bool cp_chan(const cp_zone_t *zone, int index, cp_chan_t *out)
{
    return index >= 0 && index < zone->count && cp_chan_at(zone->first + index, out);
}
