// SPDX-License-Identifier: MIT
#include "qmi.h"
#include <errno.h>
#include <string.h>

int qmi_voice_decode_calls(const qmi_msg *msg, qmi_voice_calls *out)
{
    memset(out, 0, sizeof *out);
    const bool indication = msg->type == QMI_INDICATION;
    if (indication && msg->msg != 0x2e) return -EINVAL;
    size_t len = 0;
    const uint8_t *field = qmi_find(msg, indication ? 0x01 : 0x10, &len);
    if (!field) return 0;
    if (len < 1 || field[0] > (len - 1) / 7) return -EPROTO;
    for (unsigned i = 0; i < field[0] && i < 8; i++) {
        const uint8_t *call = field + 1 + 7 * i;
        out->c[i].id = call[0];
        out->c[i].state = call[1];
        out->c[i].type = call[2];
        out->c[i].direction = call[3];
        out->c[i].mode = call[4];
        out->c[i].multiparty = call[5] != 0;
        out->n++;
    }
    return 0;
}
