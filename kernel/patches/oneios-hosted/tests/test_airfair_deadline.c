// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

typedef uint64_t mach_msg_option64_t;
typedef int32_t mach_msg_id_t;
typedef uint32_t mach_msg_size_t;
enum { MACH64_SEND_MSG = 1, MACH64_RCV_MSG = 2, MACH64_SEND_TIMEOUT = 16, MACH64_RCV_TIMEOUT = 256 };

#include "airfair-deadline.h"

int main(void)
{
    const mach_msg_option64_t rpc = MACH64_SEND_MSG | MACH64_RCV_MSG;
    assert(oneios_airfair_migration_rpc(rpc, 1200, 64, 220));
    assert(oneios_airfair_migration_rpc(rpc, 1201, 164, 44));
    assert(oneios_airfair_migration_rpc(rpc, 1202, 84, 80));
    assert(oneios_airfair_migration_rpc(rpc, 1203, 24, 60));
    assert(oneios_airfair_migration_rpc(MACH64_RCV_MSG, 1200, 0, 220));
    assert(!oneios_airfair_migration_rpc(MACH64_SEND_MSG, 1200, 64, 220));
    assert(!oneios_airfair_migration_rpc(MACH64_RCV_MSG, 1200, 64, 220));
    assert(!oneios_airfair_migration_rpc(rpc | MACH64_SEND_TIMEOUT, 1200, 64, 220));
    assert(!oneios_airfair_migration_rpc(rpc | MACH64_RCV_TIMEOUT, 1200, 64, 220));
    assert(!oneios_airfair_migration_rpc(rpc, 1200, 164, 220));
    assert(!oneios_airfair_migration_rpc(rpc, 1200, 64, 44));
    assert(!oneios_airfair_migration_rpc(rpc, 1199, 64, 220));
    assert(!oneios_airfair_migration_rpc(rpc, 1204, 64, 220));
}
