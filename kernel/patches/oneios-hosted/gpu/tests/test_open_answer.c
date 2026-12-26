// SPDX-License-Identifier: MIT
// Host test of 0119's answer table (kernel/tests/host.sh extracts it from the patch into
// oneios_gpu_open_answer.h and compiles this file with -include of that header): the one Apple escaped open range
// that kills its asker when refused (0x41476e20..0x41476e23, backboardd's shader-graph compiler) is answered with the
// served device surface (0x4149), and NOTHING else of the 0x4147xxxx family changes hands: the plug-in's progress
// markers, its text rows and telemetry, IOGPU's type 1 and the already-served 0x4148/0x4149 keep their answers.
// Compile it by hand: run kernel/tests/host.sh, or
//   awk '/oneios_gpu_open_answer_types_begin/{on=1;next} /oneios_gpu_open_answer_types_end/{on=0}
//        on{sub(/^\+/,"");print}' kernel/patches/oneios-hosted/0119-gpu-open-answer-as.patch > frag.h
//   cc -std=c11 -O1 -Wall -Wextra -include frag.h gpu/tests/test_open_answer.c
#include <stdint.h>
#include <stdio.h>

static int failures;
#define CHECK(cond)                                             \
    do {                                                        \
        if (!(cond)) {                                          \
            fprintf(stderr, "test_open_answer.c:%d: %s\n", __LINE__, #cond); \
            ++failures;                                         \
        }                                                       \
    } while (0)

// The refusal audit of out/session-logs/2026-12-03-sbcrash/xnuhost.log: every type the bridge refused that boot,
// by who asked and what the log proved. None of them killed an asker (only 0x41476e23 did, always), so none of
// them may gain an answer behind the boot's back: the plug-in READS its markers' unsupported verdict.
static const uint32_t kStillRefused[] = {
    0x1,                                    // IOGPU's own type (0111 answers it only with oneios-gpu-role=1): tolerated
    0x4147,                                 // NativeAdreno's KGSL-shaped core: unattached on the S24 Ultra
    0x4148, 0x4149,                         // already-served surfaces: never reach the answer hook
    0x41476700, 0x41476701, 0x41476702,     // the scanout phase's markers (docs/gpu.md)
    0x41476710, 0x41476711,
    0x41476800, 0x41476801, 0x41476802, 0x41476803, 0x41476814,
    0x41476a3b,
    0x41476e01, 0x41476e02, 0x41476e03, 0x41476e04,   // the self-test's init marks
    0x414770cc, 0x41477fff, 0x41477ffe,     // the streamed text rows (0039)
    0x4147c000,                             // the telemetry row starts (>= 0x8000 range sample)
};

int main(void)
{
    // The crash loop's range: all four, and the answer is the device surface.
    for (uint32_t type = 0x41476e20; type <= 0x41476e23; ++type) {
        unsigned row = 99;
        CHECK(hosted_gpu_open_answer_type(&row, type) == 0x4149);
        CHECK(row == 0);
    }
    // Outside the row on both sides: the next-lowest escaped type of the family and the one after the range.
    for (uint32_t type = 0x41476e00; type < 0x41476e20; ++type) {
        unsigned row = 99;
        CHECK(hosted_gpu_open_answer_type(&row, type) == 0);
    }
    for (uint32_t type = 0x41476e24; type <= 0x41476eff; ++type) {
        unsigned row = 99;
        CHECK(hosted_gpu_open_answer_type(&row, type) == 0);
    }
    // The whole 0x4147xxxx space: exactly the four, so the plug-in's marker vocabulary is intact.
    unsigned hits = 0;
    for (uint32_t low = 1; low <= 0xffff; ++low) {
        unsigned row = 99;
        if (hosted_gpu_open_answer_type(&row, 0x41470000u | low) != 0) ++hits;
    }
    CHECK(hits == 4);
    // A coarse sweep of everything else (stride 4093, coprime with 2^16): no stray answers anywhere.
    for (uint64_t type = 0; type <= 0xffffffffull; type += 4093) {
        unsigned row = 99;
        const uint32_t answered = hosted_gpu_open_answer_type(&row, (uint32_t) type);
        if (answered) {
            CHECK(((uint32_t) type) >= 0x41476e20 && ((uint32_t) type) <= 0x41476e23);
            CHECK(answered == 0x4149);
        }
    }
    // The audited set keeps its refusal.
    for (size_t at = 0; at < sizeof kStillRefused / sizeof kStillRefused[0]; ++at) {
        unsigned row = 99;
        CHECK(hosted_gpu_open_answer_type(&row, kStillRefused[at]) == 0);
    }
    if (failures) return 1;
    printf("0119: the escaped device open answered as the device surface, every audited refusal stands\n");
    return 0;
}
