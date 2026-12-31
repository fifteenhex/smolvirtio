// SPDX-License-Identifier: GPL-3.0-or-later
/* slop_vinput.c - see slop_vinput.h. */

#include "slop_vinput.h"

#include <stdlib.h>
#include <string.h>

/* virtio_input_config select values (virtio spec 5.8). */
#define CFG_ID_NAME   0x01
#define CFG_ID_DEVIDS 0x03
#define CFG_EV_BITS   0x11
#define CFG_ABS_INFO  0x12

/* From <linux/input-event-codes.h>, which a host program need not have. */
#define EV_SYN 0x00
#define EV_KEY 0x01
#define EV_REL 0x02
#define EV_ABS 0x03
#define SYN_REPORT 0
#define REL_WHEEL 0x08
#define ABS_X 0x00
#define ABS_Y 0x01
#define BTN_LEFT   0x110
#define BTN_RIGHT  0x111
#define BTN_MIDDLE 0x112
#define KEY_TOP    0x7f        /* highest keyboard code this offers */

#define EVQ 1024

struct ev { uint16_t type, code; uint32_t value; };

struct slop_vinput {
    slop_virtq_mem mem;
    int      w, h;
    struct ev q[EVQ];
    unsigned qh, qn;
    int      last_x, last_y;
    unsigned last_buttons;
    uint64_t delivered, dropped;
};

slop_vinput_t *slop_vinput_new(const slop_virtq_mem *mem, int w, int h)
{
    slop_vinput_t *v = calloc(1, sizeof(*v));
    if (!v)
        return NULL;
    v->mem = *mem;
    v->w = w;
    v->h = h;
    v->last_x = v->last_y = -1;
    return v;
}

void slop_vinput_free(slop_vinput_t *v)
{
    free(v);
}

/* X keysym -> Linux keycode. Shifted characters map to their unshifted
   key: a viewer sends Shift as its own key event. */
int slop_vinput_keysym_to_key(uint32_t ks)
{
    static const char *const rows[] = {
        /* index = keycode - base; one string per keyboard row */
        "1234567890-=",        /* KEY_1 = 2 */
        "qwertyuiop[]",        /* KEY_Q = 16 */
        "asdfghjkl;'`",        /* KEY_A = 30 */
        "\\zxcvbnm,./",        /* KEY_BACKSLASH = 43 */
    };
    static const int base[] = { 2, 16, 30, 43 };
    static const char *const shifted[] = {
        "!@#$%^&*()_+",
        "QWERTYUIOP{}",
        "ASDFGHJKL:\"~",
        "|ZXCVBNM<>?",
    };

    if (ks == ' ')
        return 57;
    if (ks > ' ' && ks < 0x7f) {
        for (int r = 0; r < 4; r++) {
            const char *p = strchr(rows[r], (int)ks);
            if (p)
                return base[r] + (int)(p - rows[r]);
            p = strchr(shifted[r], (int)ks);
            if (p)
                return base[r] + (int)(p - shifted[r]);
        }
        return 0;
    }
    if (ks >= 0xffbe && ks <= 0xffc7)          /* F1..F10 */
        return 59 + (int)(ks - 0xffbe);
    switch (ks) {
    case 0xff08: return 14;     /* BackSpace */
    case 0xff09: return 15;     /* Tab */
    case 0xff0d: return 28;     /* Return */
    case 0xff8d: return 96;     /* KP_Enter */
    case 0xff1b: return 1;      /* Escape */
    case 0xffff: return 111;    /* Delete */
    case 0xff50: return 102;    /* Home */
    case 0xff51: return 105;    /* Left */
    case 0xff52: return 103;    /* Up */
    case 0xff53: return 106;    /* Right */
    case 0xff54: return 108;    /* Down */
    case 0xff55: return 104;    /* Page_Up */
    case 0xff56: return 109;    /* Page_Down */
    case 0xff57: return 107;    /* End */
    case 0xff63: return 110;    /* Insert */
    case 0xffc8: return 87;     /* F11 */
    case 0xffc9: return 88;     /* F12 */
    case 0xffe1: return 42;     /* Shift_L */
    case 0xffe2: return 54;     /* Shift_R */
    case 0xffe3: return 29;     /* Control_L */
    case 0xffe4: return 97;     /* Control_R */
    case 0xffe5: return 58;     /* Caps_Lock */
    case 0xffe7: return 125;    /* Meta_L */
    case 0xffe9: return 56;     /* Alt_L */
    case 0xffea: return 100;    /* Alt_R */
    case 0xffeb: return 125;    /* Super_L */
    case 0xffec: return 126;    /* Super_R */
    default:     return 0;
    }
}

void slop_vinput_present(slop_vinput_t *v, slop_vtransport *t)
{
    static const char name[] = "fpgaslop vnc keyboard+tablet";
    unsigned e = 0;

    slop_vtransport_cfg_table(t, e++, CFG_ID_NAME, 0, name, sizeof name - 1);

    /* bustype BUS_VIRTUAL, vendor, product, version -- le16 each */
    uint16_t ids[4] = { 0x06, 0x1af4, 0x1100, 1 };
    slop_vtransport_cfg_table(t, e++, CFG_ID_DEVIDS, 0, ids, sizeof ids);

    uint8_t keys[BTN_MIDDLE / 8 + 1] = { 0 };
    for (uint32_t ks = 0x20; ks < 0x7f; ks++) {
        int k = slop_vinput_keysym_to_key(ks);
        if (k) keys[k / 8] |= (uint8_t)(1u << (k % 8));
    }
    for (uint32_t ks = 0xff00; ks <= 0xffff; ks++) {
        int k = slop_vinput_keysym_to_key(ks);
        if (k) keys[k / 8] |= (uint8_t)(1u << (k % 8));
    }
    keys[BTN_LEFT / 8]   |= (uint8_t)(1u << (BTN_LEFT % 8));
    keys[BTN_RIGHT / 8]  |= (uint8_t)(1u << (BTN_RIGHT % 8));
    keys[BTN_MIDDLE / 8] |= (uint8_t)(1u << (BTN_MIDDLE % 8));
    slop_vtransport_cfg_table(t, e++, CFG_EV_BITS, EV_KEY, keys, sizeof keys);

    uint8_t rel[REL_WHEEL / 8 + 1] = { 0 };
    rel[REL_WHEEL / 8] |= 1u << (REL_WHEEL % 8);
    slop_vtransport_cfg_table(t, e++, CFG_EV_BITS, EV_REL, rel, sizeof rel);

    uint8_t abs = (1u << ABS_X) | (1u << ABS_Y);
    slop_vtransport_cfg_table(t, e++, CFG_EV_BITS, EV_ABS, &abs, 1);

    /* virtio_input_absinfo: min, max, fuzz, flat, res -- le32 each */
    uint32_t ax[5] = { 0, (uint32_t)(v->w - 1), 0, 0, 0 };
    uint32_t ay[5] = { 0, (uint32_t)(v->h - 1), 0, 0, 0 };
    slop_vtransport_cfg_table(t, e++, CFG_ABS_INFO, ABS_X, ax, sizeof ax);
    slop_vtransport_cfg_table(t, e++, CFG_ABS_INFO, ABS_Y, ay, sizeof ay);
    while (e < 8)
        slop_vtransport_cfg_table(t, e++, 0, 0, NULL, 0);

    slop_vtransport_present(t, SLOP_VIRTIO_ID_INPUT, 0x554d4551, 0, 64);
}

static void push_ev(slop_vinput_t *v, uint16_t type, uint16_t code, int32_t value)
{
    if (v->qn == EVQ) {
        v->dropped++;
        return;
    }
    struct ev *e = &v->q[(v->qh + v->qn) % EVQ];
    e->type = type;
    e->code = code;
    e->value = (uint32_t)value;
    v->qn++;
}

void slop_vinput_key(void *user, uint32_t keysym, int down)
{
    slop_vinput_t *v = user;
    int k = slop_vinput_keysym_to_key(keysym);
    if (!k)
        return;
    push_ev(v, EV_KEY, (uint16_t)k, down ? 1 : 0);
    push_ev(v, EV_SYN, SYN_REPORT, 0);
}

void slop_vinput_key_code(void *user, uint16_t code, int down)
{
    slop_vinput_t *v = user;
    if (!code)
        return;
    push_ev(v, EV_KEY, code, down ? 1 : 0);
    push_ev(v, EV_SYN, SYN_REPORT, 0);
}

void slop_vinput_pointer(void *user, int x, int y, unsigned int buttons)
{
    slop_vinput_t *v = user;
    int any = 0;

    if (x != v->last_x) { push_ev(v, EV_ABS, ABS_X, x); v->last_x = x; any = 1; }
    if (y != v->last_y) { push_ev(v, EV_ABS, ABS_Y, y); v->last_y = y; any = 1; }
    /* RFB: bit 0 left, 1 middle, 2 right, 3 wheel up, 4 wheel down */
    static const uint16_t btn[3] = { BTN_LEFT, BTN_MIDDLE, BTN_RIGHT };
    unsigned chg = buttons ^ v->last_buttons;
    for (int b = 0; b < 3; b++)
        if (chg & (1u << b)) {
            push_ev(v, EV_KEY, btn[b], (buttons >> b) & 1);
            any = 1;
        }
    if ((chg & buttons) & 8)  { push_ev(v, EV_REL, REL_WHEEL, 1);  any = 1; }
    if ((chg & buttons) & 16) { push_ev(v, EV_REL, REL_WHEEL, -1); any = 1; }
    v->last_buttons = buttons;
    if (any)
        push_ev(v, EV_SYN, SYN_REPORT, 0);
}

int slop_vinput_poll(slop_vinput_t *v, slop_virtq *evq, slop_virtq *stsq)
{
    int done = 0;

    while (evq && v->qn) {
        slop_virtq_chain c;
        int r = slop_virtq_pop(evq, &c);
        if (r == 0)
            break;
        if (r < 0)
            return -1;
        struct ev *e = &v->q[v->qh];
        uint8_t b[8];
        memcpy(b, &e->type, 2);       /* le16, le16, le32 on this host */
        memcpy(b + 2, &e->code, 2);
        memcpy(b + 4, &e->value, 4);
        r = slop_virtq_push(evq, &c, b, c.out_len >= 8 ? 8 : 0);
        slop_virtq_chain_free(&c);
        if (r < 0)
            return -1;
        v->qh = (v->qh + 1) % EVQ;
        v->qn--;
        v->delivered++;
        done++;
    }
    while (stsq) {
        slop_virtq_chain c;
        int r = slop_virtq_pop(stsq, &c);
        if (r == 0)
            break;
        if (r < 0)
            return -1;
        r = slop_virtq_push(stsq, &c, NULL, 0);
        slop_virtq_chain_free(&c);
        if (r < 0)
            return -1;
    }
    return done;
}

void slop_vinput_stats(const slop_vinput_t *v, uint64_t *delivered,
                       uint64_t *dropped)
{
    if (delivered) *delivered = v->delivered;
    if (dropped)   *dropped = v->dropped;
}
