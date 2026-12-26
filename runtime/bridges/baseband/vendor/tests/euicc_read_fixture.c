// SPDX-License-Identifier: MIT
// Host smoke fixture for the exact read-only sequence. No kernel or radio access.
#include "../qmi/euicc_read.c"
#include <assert.h>

struct qmi_client { int unused; };
static struct qmi_client fake;
static qmi_transport transport;
static unsigned step, closed, fail_read;
static uint16_t op;

qmi_transport *qmi_qrtr_open(void) { return &transport; }
qmi_client *qmi_client_open(qmi_transport *t, unsigned service, unsigned wait, int *err)
{
    assert(t == &transport && service == QMI_SVC_UIM && wait > 0);
    *err = 0;
    return &fake;
}
void qmi_client_close(qmi_client *c) { assert(c == &fake); closed++; }
void qmi_msg_begin(qmi_buf *b, uint8_t type, uint16_t txn, uint16_t msg)
{
    assert(type == QMI_REQUEST && !txn);
    op = msg;
    b->size = 0;
}
void qmi_tlv(qmi_buf *b, uint8_t id, const void *data, size_t len)
{
    assert(b->size + len + 2 < sizeof(b->data) && len < 256);
    b->data[b->size++] = id;
    b->data[b->size++] = (uint8_t)len;
    memcpy(b->data + b->size, data, len);
    b->size += len;
}
void qmi_tlv_u8(qmi_buf *b, uint8_t id, uint8_t v) { qmi_tlv(b, id, &v, 1); }
void qmi_msg_end(qmi_buf *b) { assert(b->size > 0); }

int qmi_call_ok(qmi_client *c, qmi_buf *req, qmi_buf *reply, qmi_msg *m, int timeout, uint16_t *err)
{
    static const uint8_t id[] = { 1 };
    static const uint8_t store[] = { 1, 1, 2, 2, 10, 8, 0, 0x81, 0xe2, 0x91, 0, 3, 0xbf, 0x2d, 0, 0x10, 1, 1 };
    static const uint8_t get[] = { 1, 1, 2, 2, 7, 5, 0, 0x81, 0xc0, 0, 0, 3, 0x10, 1, 1 };
    static const uint8_t first[] = { 4, 0, 0xbf, 0x2d, 0x61, 3 };
    static const uint8_t second[] = { 5, 0, 2, 0xa0, 0, 0x90, 0 };
    static const uint8_t close[] = { 1, 1, 2, 0x11, 1, 1 };
    (void)reply;
    assert(c == &fake && timeout > 0 && err == NULL);
    const unsigned n = step++;
    if (n == 0) {
        assert(op == OPEN_CHANNEL && req->size == 22 && req->data[2] == 2 && req->data[5] == 16);
        m->tlvs = id;
        m->length = sizeof(id);
    } else if (n == 1) {
        assert(op == SEND_APDU && req->size == sizeof(store) && !memcmp(req->data, store, sizeof(store)));
        if (fail_read) return -ETIMEDOUT;
        m->tlvs = first;
        m->length = sizeof(first);
    } else if (n == 2 && !fail_read) {
        assert(op == SEND_APDU && req->size == sizeof(get) && !memcmp(req->data, get, sizeof(get)));
        m->tlvs = second;
        m->length = sizeof(second);
    } else {
        assert(n == (fail_read ? 2u : 3u));
        assert(op == CLOSE_CHANNEL && req->size == sizeof(close) && !memcmp(req->data, close, sizeof(close)));
    }
    return 0;
}

const uint8_t *qmi_find(const qmi_msg *m, uint8_t id, size_t *len)
{
    assert(id == 0x10);
    *len = m->length;
    return m->tlvs;
}

int main(void)
{
    uint8_t out[32];
    assert(oneios_euicc_profiles(2, out, sizeof(out)) == 5);
    assert(!memcmp(out, "\xbf\x2d\x02\xa0\x00", 5));
    assert(step == 4 && closed == 1);
    step = 0;
    fail_read = 1;
    assert(oneios_euicc_profiles(2, out, sizeof(out)) == -ETIMEDOUT);
    assert(step == 3 && closed == 2);
    assert(oneios_euicc_profiles(0, out, sizeof(out)) == -EINVAL);
    return 0;
}
