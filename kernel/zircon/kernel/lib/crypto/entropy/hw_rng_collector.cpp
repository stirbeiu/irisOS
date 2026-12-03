// Copyright 2017 The Fuchsia Authors
//
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

#include <lib/crypto/entropy/hw_rng_collector.h>

#include <dev/hw_rng.h>
#include <zircon/errors.h>

namespace crypto {

namespace entropy {

zx_status_t HwRngCollector::GetInstance(Collector** ptr) {
#if ARCH_X86
    static HwRngCollector instance;
    *ptr = &instance;
    return ZX_OK;
#elif ARCH_ARM64
    uint64_t isar0 = 0;
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
    if (((isar0 >> 60) & 0xf) != 0) {
        static HwRngCollector instance;
        *ptr = &instance;
        return ZX_OK;
    }
    *ptr = nullptr;
    return ZX_ERR_NOT_SUPPORTED;
#else
    *ptr = nullptr;
    return ZX_ERR_NOT_SUPPORTED;
#endif
}

HwRngCollector::HwRngCollector()
    : Collector("hw_rng", /* entropy_per_1000_bytes */ 8000) {
}

size_t HwRngCollector::DrawEntropy(uint8_t* buf, size_t len) {
    // Especially on systems that have RdRand but not RdSeed, avoid parallel
    // accesses. Per the Intel documentation, properly using RdRand to seed a
    // CPRNG requires careful access patterns, to avoid multiple RNG draws from
    // the same physical seed (see ZX-983).
    fbl::AutoLock guard(&lock_);

#if ARCH_ARM64
    size_t written = 0;
    while (written < len) {
        uint64_t val = 0;
        __asm__ volatile("mrs %0, s3_3_c2_c4_0" : "=r"(val));
        size_t to_copy = (len - written < sizeof(val)) ? (len - written) : sizeof(val);
        for (size_t i = 0; i < to_copy; i++) {
            buf[written + i] = static_cast<uint8_t>((val >> (i * 8)) & 0xff);
        }
        written += to_copy;
    }
    return written;
#else
    // TODO(andrewkrieger): Remove the dev/hw_rng API and move the relevant code
    // directly into this class.
    return hw_rng_get_entropy(buf, len, /* block */ true);
#endif
}

} // namespace entropy

} // namespace crypto
