// SPDX-License-Identifier: GPL-3.0-or-later
// Wire format shared with larp-shader/emit/lower/probe.rs. A probe grid
// can exceed 65536 entries in native UHD. Bit 30 carries the extra index
// bit for 128 rays per probe. Preserve every other high field (sentinels).
uint2 screen_probe_indices(uint word)
{
    bool extended = (word >> 23u) == 128u;
    uint probe = (word & 65535u) | (extended ? 65536u : 0u);
    uint ray = (word >> 16u) & (extended ? 127u : 65535u);
    return uint2(probe, ray);
}
