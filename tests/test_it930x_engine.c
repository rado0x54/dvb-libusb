/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * IT930x engine test: discovery, firmware selection and retunes — no
 * hardware. usbq, the bridge layer and the board table are fakes; the
 * firmware loader is the real one, reading from a temporary directory.
 *
 * Proves that:
 *   - discovery opens every stick, also several with the same VID:PID,
 *     honours `max`, and skips one that can't be opened;
 *   - request_firmware returns -ENOENT only for a missing blob, keeps
 *     other errors, and still finds a good copy in a later directory;
 *   - the engine uses the fallback image only when the preferred one
 *     is missing, not when it exists but can't be loaded;
 *   - a rejected retune leaves a running capture alone.
 */

#include "dvb_it930x/dvb_it930x.h"
#include "dvb_it930x_priv.h"

#include "usbq/usbq.h"
#include <linuxdvbkpi/firmware_root.h>
#include <linuxdvbkpi/linuxdvbkpi.h>
#include <linux/dvb/frontend.h>
#include <linux/firmware.h>

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define VIDPID    "1234:5678"
/* Names no real firmware directory contains: the loader also looks in
 * the system paths. */
#define FW_PREF   "dvb-libusb-test-preferred.fw"
#define FW_FALLBK "dvb-libusb-test-fallback.fw"

static int failures;

#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            failures++;                                                     \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);            \
            fprintf(stderr, __VA_ARGS__);                                   \
            fprintf(stderr, "\n");                                          \
        }                                                                   \
    } while (0)

/* ---- Fake usbq ------------------------------------------------------ */

struct usbq_dev {
    uint8_t bus, addr;
    int     unopenable;
};

static struct usbq_dev sticks[4];
static int             n_sticks;
static int             open_handles;

int  usbq_init(void) { return 0; }
void usbq_shutdown(void) {}

static usbq_dev_t *open_stick(struct usbq_dev *s) {
    if (s->unopenable) return NULL;
    open_handles++;
    return s;
}

usbq_dev_t *usbq_open(const char *vidpid) {
    if (strcmp(vidpid, VIDPID) != 0 || !n_sticks) return NULL;
    return open_stick(&sticks[0]);      /* first match, like libusb */
}

usbq_dev_t *usbq_open_by_addr(uint8_t bus, uint8_t addr) {
    for (int i = 0; i < n_sticks; i++)
        if (sticks[i].bus == bus && sticks[i].addr == addr)
            return open_stick(&sticks[i]);
    return NULL;
}

void usbq_close(usbq_dev_t *dev) { (void)dev; open_handles--; }

int usbq_get_vidpid(usbq_dev_t *dev, uint16_t *vid, uint16_t *pid) {
    (void)dev;
    *vid = 0x1234;
    *pid = 0x5678;
    return 0;
}

int usbq_get_bus_devaddr(usbq_dev_t *dev, uint8_t *bus, uint8_t *addr) {
    *bus  = dev->bus;
    *addr = dev->addr;
    return 0;
}

int usbq_enumerate(const char *vidpid, usbq_device_info_t *out, int max) {
    if (strcmp(vidpid, VIDPID) != 0) return 0;
    int n = 0;
    for (; n < n_sticks && n < max; n++) {
        strcpy(out[n].vidpid, VIDPID);
        out[n].bus_number     = sticks[n].bus;
        out[n].device_address = sticks[n].addr;
    }
    return n;
}

int usbq_claim_interface(usbq_dev_t *d, int i) { (void)d; (void)i; return 0; }
int usbq_release_interface(usbq_dev_t *d, int i) { (void)d; (void)i; return 0; }
int usbq_disconnect_kernel_driver(usbq_dev_t *d) { (void)d; return 0; }

static int dummy;

usbq_stream_t *usbq_stream_open(usbq_dev_t *d, const usbq_stream_cfg_t *c) {
    (void)d; (void)c;
    return (usbq_stream_t *)&dummy;
}
void usbq_stream_close(usbq_stream_t *s) { (void)s; }
void usbq_stream_flush(usbq_stream_t *s) { (void)s; }
int  usbq_stream_read(usbq_stream_t *s, void *b, size_t n, uint32_t t) {
    (void)s; (void)b; (void)n; (void)t;
    return 0;
}

/* ---- Fake bridge ----------------------------------------------------- */

static int  cold;         /* bridge needs a firmware download */
static char downloaded;   /* first byte of the last image, 0 = none */

it930x_dev_t *it930x_open(usbq_dev_t *usb) { return (it930x_dev_t *)usb; }
void it930x_close(it930x_dev_t *d) { (void)d; }

int it930x_identify(it930x_dev_t *d, uint16_t *type, uint8_t *ver) {
    (void)d;
    *type = IT930X_CHIP_IT9303;
    *ver  = 1;
    return 0;
}
int it930x_fw_version(it930x_dev_t *d, uint32_t *v) {
    (void)d;
    *v = cold ? 0 : 0x01000000;
    return 0;
}
int it930x_fw_download(it930x_dev_t *d, const uint8_t *data, size_t size,
                       uint32_t *v) {
    (void)d;
    downloaded = size ? (char)data[0] : 0;
    *v = 0x01000000;
    return 0;
}
int it930x_wr_reg(it930x_dev_t *d, uint32_t r, uint8_t v) {
    (void)d; (void)r; (void)v;
    return 0;
}
int it930x_clear_cascade(it930x_dev_t *d) { (void)d; return 0; }
int it930x_setup(it930x_dev_t *d, uint32_t n) { (void)d; (void)n; return 0; }

static int port_on, port_stops;

int it930x_ts_port_start(it930x_dev_t *d, int p) {
    (void)d; (void)p;
    port_on = 1;
    return 0;
}
int it930x_ts_port_stop(it930x_dev_t *d, int p) {
    (void)d; (void)p;
    port_on = 0;
    port_stops++;
    return 0;
}

/* ---- Fake board table ------------------------------------------------ */

static int tunes;

static int fe_set_frontend(struct dvb_frontend *fe) {
    (void)fe;
    tunes++;
    return 0;
}

static struct dvb_frontend test_fe = {
    .ops = {
        .info = {
            .frequency_min_hz = 54000000,
            .frequency_max_hz = 1002000000,
        },
        .set_frontend = fe_set_frontend,
    },
};

static int board_ok(it930x_dev_t *b) { (void)b; return 0; }
static int board_attach(it930x_dev_t *b, struct dvb_frontend **fe) {
    (void)b;
    *fe = &test_fe;
    return 0;
}

static const char *test_vidpids[] = { "1234:0001", VIDPID, NULL };
static const char *const test_firmware[] = { FW_PREF, FW_FALLBK, NULL };
static const uint32_t test_delsys[] = { SYS_ATSC };

const it930x_board_t it930x_board_table[] = {
    {
        .name                   = "test board",
        .vidpids                = test_vidpids,
        .firmware               = test_firmware,
        .usb_frame_bytes        = 188 * 256,
        .power_up               = board_ok,
        .reset_frontend         = board_ok,
        .attach                 = board_attach,
        .supported_delsys       = test_delsys,
        .supported_delsys_count = 1,
    },
    {0},
};

/* ---- Discovery -------------------------------------------------------- */

static void set_sticks(int n) {
    memset(sticks, 0, sizeof(sticks));
    for (int i = 0; i < n; i++) {
        sticks[i].bus  = 2;
        sticks[i].addr = (uint8_t)(3 + i);
    }
    n_sticks = n;
}

static void test_discovery(void) {
    dvb_frontend_handle_t *h[4] = {0};
    cold = 0;

    set_sticks(0);
    CHECK(dvb_it930x_discover_all(h, 4) == 0, "found a stick on an empty bus");
    dvb_it930x_shutdown();

    set_sticks(3);
    int n = dvb_it930x_discover_all(h, 4);
    CHECK(n == 3, "3 identical sticks: discovered %d", n);
    for (int i = 0; i < n; i++)
        CHECK(h[i]->bus_number == 2 && h[i]->device_address == 3 + i,
              "handle %d is device %d", i, h[i]->device_address);
    dvb_it930x_shutdown();
    CHECK(open_handles == 0, "%d USB handle(s) leaked", open_handles);

    n = dvb_it930x_discover_all(h, 2);
    CHECK(n == 2, "max 2: discovered %d", n);
    CHECK(open_handles == 2, "max 2: %d USB handles open", open_handles);
    dvb_it930x_shutdown();

    sticks[0].unopenable = 1;
    n = dvb_it930x_discover_all(h, 4);
    CHECK(n == 2, "first of 3 can't be opened: discovered %d", n);
    dvb_it930x_shutdown();
    CHECK(open_handles == 0, "%d USB handle(s) leaked", open_handles);
}

/* ---- Firmware ---------------------------------------------------------- */

static char dir_a[512], dir_b[512];

static const char *path_in(const char *dir, const char *name) {
    static char p[1024];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    return p;
}

static void put(const char *dir, const char *name, char first_byte) {
    FILE *f = fopen(path_in(dir, name), "wb");
    if (!f || fputc(first_byte, f) == EOF || fclose(f) != 0) {
        perror("writing test firmware");
        exit(1);
    }
}

/* A blob that exists but can't be opened, for root too: a symlink to
 * itself (ELOOP). */
static void put_broken(const char *dir, const char *name) {
    if (symlink(name, path_in(dir, name)) != 0) {
        perror("symlink");
        exit(1);
    }
}

static void clear_dirs(void) {
    unlink(path_in(dir_a, FW_PREF));
    unlink(path_in(dir_a, FW_FALLBK));
    unlink(path_in(dir_b, FW_PREF));
}

static int request(const char *name, char *first_byte) {
    const struct firmware *fw = NULL;
    int rc = request_firmware(&fw, name, NULL);
    *first_byte = rc == 0 ? (char)fw->data[0] : 0;
    release_firmware(fw);
    return rc;
}

static void test_loader(void) {
    char c;
    int rc;

    /* dir_a is searched before dir_b. */
    linuxdvbkpi_set_firmware_root(dir_a);
    setenv("FIRMWARE_DIR", dir_b, 1);

    rc = request(FW_PREF, &c);
    CHECK(rc == -ENOENT, "missing blob: %d", rc);

    put_broken(dir_a, FW_PREF);
    rc = request(FW_PREF, &c);
    CHECK(rc == -ELOOP, "broken blob, no other copy: %d", rc);

    put(dir_b, FW_PREF, 'B');
    rc = request(FW_PREF, &c);
    CHECK(rc == 0 && c == 'B', "good copy in a later directory: %d", rc);
    clear_dirs();

    /* Permission errors don't apply to root. */
    if (geteuid() != 0) {
        put(dir_a, FW_PREF, 'A');
        chmod(path_in(dir_a, FW_PREF), 0);
        rc = request(FW_PREF, &c);
        CHECK(rc == -EACCES, "unreadable blob: %d", rc);
        clear_dirs();
    }

    CHECK(mkdir(path_in(dir_a, FW_PREF), 0700) == 0, "mkdir");
    rc = request(FW_PREF, &c);
    CHECK(rc == -EINVAL, "directory instead of a blob: %d", rc);
    rmdir(path_in(dir_a, FW_PREF));

    unsetenv("FIRMWARE_DIR");
}

static int cold_start(void) {
    dvb_frontend_handle_t *h[1] = {0};
    downloaded = 0;
    int n = dvb_it930x_discover_all(h, 1);
    dvb_it930x_shutdown();
    CHECK(open_handles == 0, "%d USB handle(s) leaked", open_handles);
    return n;
}

static void test_selection(void) {
    linuxdvbkpi_set_firmware_root(dir_a);
    set_sticks(1);
    cold = 1;

    CHECK(cold_start() == 0 && !downloaded, "started without firmware");

    put(dir_a, FW_FALLBK, 'F');
    CHECK(cold_start() == 1 && downloaded == 'F',
          "preferred missing: fallback not used");

    put_broken(dir_a, FW_PREF);
    CHECK(cold_start() == 0 && !downloaded,
          "preferred broken: silently loaded '%c'", downloaded);
    unlink(path_in(dir_a, FW_PREF));

    put(dir_a, FW_PREF, 'P');
    CHECK(cold_start() == 1 && downloaded == 'P', "preferred not used");
    clear_dirs();
}

/* ---- Retune ------------------------------------------------------------ */

static void test_retune(void) {
    dvb_frontend_handle_t *h[1] = {0};
    const struct dtv_frontend_properties *c = &test_fe.dtv_property_cache;
    set_sticks(1);
    cold = 0;
    CHECK(dvb_it930x_discover_all(h, 1) == 1, "discover");
    if (!h[0]) return;

    dvb_tune_params_t p = {
        .delsys = SYS_ATSC, .freq_hz = 521000000, .bandwidth_hz = 8000000,
        .stream_id = -1,
    };
    CHECK(h[0]->ops->tune(h[0]->engine_state, &p) == 0 && port_on, "tune");
    CHECK(c->bandwidth_hz == 6000000, "bandwidth %u", c->bandwidth_hz);

    static const struct { uint32_t delsys, freq_hz; int rc; } bad[] = {
        { SYS_ATSC, 0,          -ERANGE },
        { SYS_ATSC, 53999999,   -ERANGE },
        { SYS_ATSC, 1002000001, -ERANGE },
        { SYS_DVBT, 521000000,  -EINVAL },
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        port_stops = tunes = 0;
        p.delsys  = bad[i].delsys;
        p.freq_hz = bad[i].freq_hz;
        int rc = h[0]->ops->tune(h[0]->engine_state, &p);
        CHECK(rc == bad[i].rc, "bad tune %zu returned %d", i, rc);
        CHECK(port_on && !port_stops && !tunes,
              "bad tune %zu disturbed the capture", i);
        CHECK(c->frequency == 521000000 && c->delivery_system == SYS_ATSC,
              "bad tune %zu changed the property cache", i);
    }

    p.delsys  = SYS_ATSC;
    p.freq_hz = 509000000;
    port_stops = 0;
    CHECK(h[0]->ops->tune(h[0]->engine_state, &p) == 0 && port_stops == 1 &&
          port_on && c->frequency == 509000000, "good retune");
    dvb_it930x_shutdown();
}

int main(void) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = "/tmp";
    snprintf(dir_a, sizeof(dir_a), "%s/it930x-test-%ld-a", tmp, (long)getpid());
    snprintf(dir_b, sizeof(dir_b), "%s/it930x-test-%ld-b", tmp, (long)getpid());
    if (mkdir(dir_a, 0700) != 0 || mkdir(dir_b, 0700) != 0) {
        perror("mkdir");
        return 1;
    }
    unsetenv("FIRMWARE_DIR");

    test_discovery();
    test_loader();
    test_selection();
    test_retune();

    rmdir(dir_a);
    rmdir(dir_b);

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("it930x engine tests passed\n");
    return 0;
}
