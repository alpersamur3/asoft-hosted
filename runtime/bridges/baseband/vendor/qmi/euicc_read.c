// SPDX-License-Identifier: MIT
// Read-only ES10c GetProfilesInfo via a private UIM logical channel.
// QMI TLV layouts: libqmi data/qmi-service-uim.json; the ISD-R and
// ES10c commands are defined by GSMA SGP.22. No generic command entry point.
#include "qmi.h"
#include <errno.h>
#include <string.h>

enum { OPEN_CHANNEL = 0x42, CLOSE_CHANNEL = 0x3f, SEND_APDU = 0x3b, WAIT_MS = 1500 };

static int profiles_read(qmi_client *client, uint8_t slot, uint8_t channel, uint8_t *out, size_t cap)
{
    // One final STORE DATA block: the only permitted request is GetProfilesInfo.
    uint8_t cmd[] = { 0, 0, 0x80 | channel, 0xe2, 0x91, 0, 3, 0xbf, 0x2d, 0 };
    cmd[0] = sizeof(cmd) - 2;
    size_t cmd_len = sizeof(cmd), used = 0;
    for (unsigned part = 0; part < 16; part++) {
        qmi_buf req, reply;
        qmi_msg msg;
        qmi_msg_begin(&req, QMI_REQUEST, 0, SEND_APDU);
        qmi_tlv_u8(&req, 0x01, slot);
        qmi_tlv(&req, 0x02, cmd, cmd_len);
        qmi_tlv_u8(&req, 0x10, channel);
        qmi_msg_end(&req);
        int rc = qmi_call_ok(client, &req, &reply, &msg, WAIT_MS, NULL);
        if (rc) return rc;
        size_t len;
        const uint8_t *data = qmi_find(&msg, 0x10, &len);
        if (!data || len < 4 || ((size_t)data[0] | (size_t)data[1] << 8) != len - 2)
            return -EPROTO;
        const uint8_t sw1 = data[len - 2], sw2 = data[len - 1];
        size_t payload = len - 4;
        if (payload > cap - used) return -EOVERFLOW;
        memcpy(out + used, data + 2, payload);
        used += payload;
        if (sw1 == 0x90 && sw2 == 0) return (int)used;
        if (sw1 != 0x61 && sw1 != 0x6c) return -EREMOTEIO;
        // Follow response chaining only. A 6c correction is accepted only for GET RESPONSE.
        if (sw1 == 0x6c && (cmd[3] != 0xc0 || payload)) return -EPROTO;
        cmd[0] = 5;
        cmd[3] = 0xc0;
        cmd[4] = cmd[5] = 0;
        cmd[6] = sw2;
        cmd_len = 7;
    }
    return -EOVERFLOW;
}

int oneios_euicc_profiles(uint8_t slot, uint8_t *out, size_t cap)
{
    if (slot < 1 || slot > 2 || !out || cap == 0 || cap > 8192) return -EINVAL;
    qmi_transport *t = qmi_qrtr_open();
    if (!t) return -errno;
    int rc = 0;
    qmi_client *client = qmi_client_open(t, QMI_SVC_UIM, WAIT_MS, &rc);
    if (!client) return rc ? rc : -ENODEV; // open took ownership of t.

    static const uint8_t isdr[] = { 16, 0xa0, 0, 0, 5, 0x59, 0x10, 0x10, 0xff,
                                   0xff, 0xff, 0xff, 0x89, 0, 0, 1, 0 };
    qmi_buf req, reply;
    qmi_msg msg;
    qmi_msg_begin(&req, QMI_REQUEST, 0, OPEN_CHANNEL);
    qmi_tlv_u8(&req, 0x01, slot);
    qmi_tlv(&req, 0x10, isdr, sizeof(isdr));
    qmi_msg_end(&req);
    rc = qmi_call_ok(client, &req, &reply, &msg, WAIT_MS, NULL);
    if (!rc) {
        size_t len;
        const uint8_t *id = qmi_find(&msg, 0x10, &len);
        if (!id || len != 1 || !*id) {
            rc = -EPROTO;
        } else {
            uint8_t channel = *id;
            rc = channel <= 3 ? profiles_read(client, slot, channel, out, cap) : -ENOTSUP;
            // Close only the channel that we opened, including on timeout and decode failure.
            qmi_msg_begin(&req, QMI_REQUEST, 0, CLOSE_CHANNEL);
            qmi_tlv_u8(&req, 0x01, slot);
            qmi_tlv_u8(&req, 0x11, channel);
            qmi_msg_end(&req);
            int closed = qmi_call_ok(client, &req, &reply, &msg, WAIT_MS, NULL);
            if (rc >= 0 && closed) rc = closed;
        }
    }
    qmi_client_close(client);
    return rc;
}
