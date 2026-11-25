/*
 ***********************************************************************************************************************
 *
 *  Copyright (c) 2007-2024 Advanced Micro Devices, Inc. All Rights Reserved.
 *
 *  Permission is hereby granted, free of charge, to any person obtaining a copy
 *  of this software and associated documentation files (the "Software"), to deal
 *  in the Software without restriction, including without limitation the rights
 *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *  copies of the Software, and to permit persons to whom the Software is
 *  furnished to do so, subject to the following conditions:
 *
 *  The above copyright notice and this permission notice shall be included in all
 *  copies or substantial portions of the Software.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 *
 **********************************************************************************************************************/

// GFX10 RB+ volume address equations, sixteen pipes and eight packers.
// Each pair contains the output-bit masks for two adjacent coordinate bits.
// Source: AMD PAL c5e800072a32f68b6ccc4422936d96167c6e0728, gfx10SwizzlePattern.h.
struct VolumePattern { std::uint32_t x[6], y[6], z[6]; };
static constexpr VolumePattern kVolumePatterns[6][5] = {
    { // 4K_S3
        {{0x00020001u, 0x02000040u, 0, 0, 0, 0}, {0x00200008u, 0x08000100u, 0, 0, 0, 0}, {0x00100004u, 0x04000080u, 0, 0, 0, 0}},
        {{0x00400002u, 0x00000200u, 0, 0, 0, 0}, {0x00200008u, 0x08000100u, 0, 0, 0, 0}, {0x00100004u, 0x04000080u, 0, 0, 0, 0}},
        {{0x00400004u, 0x00000200u, 0, 0, 0, 0}, {0x00200008u, 0x08000100u, 0, 0, 0, 0}, {0x00800010u, 0x00000400u, 0, 0, 0, 0}},
        {{0x00400008u, 0x00000200u, 0, 0, 0, 0}, {0x01000020u, 0x00000800u, 0, 0, 0, 0}, {0x00800010u, 0x00000400u, 0, 0, 0, 0}},
        {{0x02000040u, 0, 0, 0, 0, 0}, {0x01000020u, 0x00000800u, 0, 0, 0, 0}, {0x00800010u, 0x00000400u, 0, 0, 0, 0}},
    },
    { // 64K_S3
        {{0x00020001u, 0x02000040u, 0x80001000u, 0, 0, 0}, {0x00200008u, 0x08000100u, 0x00004000u, 0, 0, 0}, {0x00100004u, 0x04000080u, 0x00002000u, 0, 0, 0}},
        {{0x00400002u, 0x10000200u, 0x00008000u, 0, 0, 0}, {0x00200008u, 0x08000100u, 0x00004000u, 0, 0, 0}, {0x00100004u, 0x04000080u, 0x00002000u, 0, 0, 0}},
        {{0x00400004u, 0x10000200u, 0x00008000u, 0, 0, 0}, {0x00200008u, 0x08000100u, 0x00004000u, 0, 0, 0}, {0x00800010u, 0x20000400u, 0, 0, 0, 0}},
        {{0x00400008u, 0x10000200u, 0x00008000u, 0, 0, 0}, {0x01000020u, 0x40000800u, 0, 0, 0, 0}, {0x00800010u, 0x20000400u, 0, 0, 0, 0}},
        {{0x02000040u, 0x80001000u, 0, 0, 0, 0}, {0x01000020u, 0x40000800u, 0, 0, 0, 0}, {0x00800010u, 0x20000400u, 0, 0, 0, 0}},
    },
    { // 64K_S3_T
        {{0x00020001u, 0x02000040u, 0x84001800u, 0, 0, 0}, {0x00200008u, 0x08000100u, 0x00004400u, 0, 0, 0}, {0x00100004u, 0x04000080u, 0x00002800u, 0, 0, 0}},
        {{0x00400002u, 0x18000200u, 0x00008400u, 0, 0, 0}, {0x00200008u, 0x08000100u, 0x00004400u, 0, 0, 0}, {0x00100004u, 0x04000080u, 0x00002800u, 0, 0, 0}},
        {{0x00400004u, 0x18000200u, 0x00008400u, 0, 0, 0}, {0x00200008u, 0x08000100u, 0x00004400u, 0, 0, 0}, {0x00800010u, 0x28000400u, 0, 0, 0, 0}},
        {{0x00400008u, 0x18000200u, 0x00008400u, 0, 0, 0}, {0x01000020u, 0x44000800u, 0, 0, 0, 0}, {0x00800010u, 0x28000400u, 0, 0, 0, 0}},
        {{0x02000040u, 0x84001800u, 0, 0, 0, 0}, {0x01000020u, 0x44000800u, 0, 0, 0, 0}, {0x00800010u, 0x28000400u, 0, 0, 0, 0}},
    },
    { // 4K_S3_X
        {{0x00020001u, 0x02000040u, 0x04000800u, 0x00000100u, 0, 0}, {0x00200008u, 0x08000100u, 0x02000400u, 0, 0, 0}, {0x00100004u, 0x04000080u, 0x02000800u, 0x00000100u, 0, 0}},
        {{0x00400002u, 0x08000200u, 0x01000400u, 0, 0, 0}, {0x00200008u, 0x08000100u, 0x02000400u, 0, 0, 0}, {0x00100004u, 0x04000080u, 0x02000800u, 0x00000100u, 0, 0}},
        {{0x00400004u, 0x08000200u, 0x01000400u, 0, 0, 0}, {0x00200008u, 0x08000100u, 0x02000400u, 0, 0, 0}, {0x00800010u, 0x08000400u, 0x01000200u, 0, 0, 0}},
        {{0x00400008u, 0x08000200u, 0x01000400u, 0, 0, 0}, {0x01000020u, 0x04000800u, 0x00000200u, 0, 0, 0}, {0x00800010u, 0x08000400u, 0x01000200u, 0, 0, 0}},
        {{0x02000040u, 0x04000800u, 0x00000100u, 0, 0, 0}, {0x01000020u, 0x04000800u, 0x00000200u, 0, 0, 0}, {0x00800010u, 0x08000400u, 0x01000200u, 0, 0, 0}},
    },
    { // 64K_S3_X
        {{0x00020001u, 0x02000040u, 0x84001800u, 0x00000100u, 0, 0}, {0x00200008u, 0x08000100u, 0x02004400u, 0, 0, 0}, {0x00100004u, 0x04000080u, 0x02002800u, 0x00000100u, 0, 0}},
        {{0x00400002u, 0x18000200u, 0x01008400u, 0, 0, 0}, {0x00200008u, 0x08000100u, 0x02004400u, 0, 0, 0}, {0x00100004u, 0x04000080u, 0x02002800u, 0x00000100u, 0, 0}},
        {{0x00400004u, 0x18000200u, 0x01008400u, 0, 0, 0}, {0x00200008u, 0x08000100u, 0x02004400u, 0, 0, 0}, {0x00800010u, 0x28000400u, 0x01000200u, 0, 0, 0}},
        {{0x00400008u, 0x18000200u, 0x01008400u, 0, 0, 0}, {0x01000020u, 0x44000800u, 0x00000200u, 0, 0, 0}, {0x00800010u, 0x28000400u, 0x01000200u, 0, 0, 0}},
        {{0x02000040u, 0x84001800u, 0x00000100u, 0, 0, 0}, {0x01000020u, 0x44000800u, 0x00000200u, 0, 0, 0}, {0x00800010u, 0x28000400u, 0x01000200u, 0, 0, 0}},
    },
    { // 64K_D3_X
        {{0x00020001u, 0x40000040u, 0x08000200u, 0x01000400u, 0, 0}, {0x00100008u, 0x10000400u, 0x04000300u, 0x01000800u, 0, 0}, {0x00200004u, 0x20000080u, 0x00008000u, 0, 0, 0}},
        {{0x00100002u, 0x80002000u, 0x08000200u, 0x01000400u, 0, 0}, {0x00400008u, 0x10000400u, 0x04000300u, 0x01000800u, 0, 0}, {0x00200004u, 0x08000080u, 0x00004000u, 0, 0, 0}},
        {{0x00100004u, 0x80002000u, 0x08000200u, 0x01000400u, 0, 0}, {0x00400008u, 0x10000400u, 0x04000300u, 0x01000800u, 0, 0}, {0x00800020u, 0x40000800u, 0, 0, 0, 0}},
        {{0x00400008u, 0x80002000u, 0x08000200u, 0x01000400u, 0, 0}, {0x04000010u, 0x40001000u, 0x04000300u, 0x01000800u, 0, 0}, {0x00800020u, 0x01000800u, 0, 0, 0, 0}},
        {{0x04000010u, 0x80002000u, 0x08000200u, 0x01000400u, 0, 0}, {0x02000040u, 0x40001000u, 0x04000300u, 0x01000800u, 0, 0}, {0x00800020u, 0x01000800u, 0, 0, 0, 0}},
    },
};
