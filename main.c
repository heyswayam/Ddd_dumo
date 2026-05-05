/*
 * ddd_pair_dump - PS5 BD Drive Pairing Pipeline Dump
 *
 * Stage 1: GET_NONCE       — 16-byte nonce from SBL
 * Stage 2: GET_DRIVE_CERT  — 224-byte cert from BD drive via SCSI
 * Stage 3: GEN_REGISTER    — ~400-byte request blob from SBL
 * Stage 4: GET_STATUS      — current pairing state
 *
 * Binary data saved to /data/ddd_dump_*
 *
 * Build with -DVERBOSE for full hexdumps and CDB details.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include <cam/cam.h>
#include <cam/cam_ccb.h>
#include <cam/scsi/scsi_pass.h>

#include <ps5/kernel.h>

typedef struct notify_request {
    char useless1[45];
    char message[3075];
} notify_request_t;

int sceKernelSendNotificationRequest(int, notify_request_t*, size_t, int);

static void notify(const char *msg) {
    notify_request_t req;
    bzero(&req, sizeof(req));
    strncpy(req.message, msg, sizeof(req.message));
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

#define DDD_GET_NONCE       0xC0284401
#define DDD_GEN_REGISTER    0xC0284402
#define DDD_CHECK_REGISTER  0xC0284403
#define DDD_GET_STATUS      0xC0284406

struct ddd_ioctl {
    uint8_t  pad[4];
    int32_t  in_size;
    uint8_t *in_buf;
    int32_t  out_size;
    uint8_t *out_buf;
    uint32_t status;
    uint32_t pad2;
};

static void hexdump(const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (i % 16 == 0 && i > 0) printf("\n");
        if (i % 16 == 0) printf("  %04zx: ", i);
        printf("%02x ", data[i]);
    }
    printf("\n");
}

static void save_file(const char *path, const uint8_t *data, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        printf("  save failed: %s\n", strerror(errno));
        return;
    }
    write(fd, data, len);
    close(fd);
    printf("  -> %zu bytes to %s\n", len, path);
}

static uint32_t ddd_call(int fd, unsigned long code, uint8_t *in, int in_size,
                         uint8_t *out, int out_size) {
    struct ddd_ioctl arg;
    memset(&arg, 0, sizeof(arg));
    arg.in_size = in_size;
    arg.in_buf = in;
    arg.out_size = out_size;
    arg.out_buf = out;

    int ret = ioctl(fd, code, &arg);
    if (ret != 0) {
        printf("  ioctl failed: %s (errno=%d)\n", strerror(errno), errno);
        return 0xFFFFFFFF;
    }
    return arg.status;
}

static int find_pass_device(void) {
    char path[32];
    for (int i = 0; i < 10; i++) {
        snprintf(path, sizeof(path), "/dev/pass%d", i);
        int fd = open(path, O_RDWR);
        if (fd >= 0) {
            printf("  opened %s fd=%d\n", path, fd);
            return fd;
        }
    }
    printf("  no /dev/pass* device found\n");
    return -1;
}

static int scsi_cmd(int fd, uint8_t *cdb, int cdb_len,
                    uint8_t *data, uint32_t data_len, uint32_t cam_dir) {
    union ccb ccb;
    memset(&ccb, 0, sizeof(ccb));

    cam_fill_csio(&ccb.csio, 0, NULL,
                  cam_dir | CAM_DEV_QFRZDIS,
                  CAM_TAG_ACTION_NONE,
                  data, data_len,
                  sizeof(ccb.csio.sense_data),
                  cdb_len, 10000);

    memcpy(ccb.csio.cdb_io.cdb_bytes, cdb, cdb_len);

    if (ioctl(fd, CAMIOCOMMAND, &ccb) < 0) {
        printf("  CAMIOCOMMAND: %s\n", strerror(errno));
        return -1;
    }

    uint32_t status = ccb.ccb_h.status & CAM_STATUS_MASK;
    if (status != CAM_REQ_CMP) {
        printf("  CAM status=0x%x scsi_status=0x%02x\n",
               ccb.ccb_h.status, ccb.csio.scsi_status);
        return -1;
    }
    return 0;
}

int main(void) {
    notify("ddd_pair_dump starting...");

    pid_t mypid = getpid();
    kernel_set_ucred_authid(mypid, 0x4800000000000010ULL);
    uint8_t caps[16];
    kernel_get_ucred_caps(mypid, caps);
    caps[7] |= 0x40;
    kernel_set_ucred_caps(mypid, caps);
    setuid(0);

    int ddd_fd = open("/dev/ddd", O_RDWR);
    if (ddd_fd < 0) {
        printf("/dev/ddd: %s\n", strerror(errno));
        return 1;
    }

    printf("=== BD Drive Pairing Pipeline ===\n\n");

    /* Stage 1: GET_NONCE */
    printf("--- Stage 1: GET_NONCE (0xC0284401) ---\n");

    uint8_t nonce[16];
    memset(nonce, 0, sizeof(nonce));

    uint32_t st = ddd_call(ddd_fd, DDD_GET_NONCE, NULL, 0, nonce, 16);
    printf("  status: 0x%08x\n", st);
    if (st == 0) {
        hexdump(nonce, 16);
        save_file("/data/ddd_dump_nonce.bin", nonce, 16);
    } else {
        printf("  FAILED\n");
    }

    /* Stage 2: GET_DRIVE_CERT via SCSI */
    printf("\n--- Stage 2: GET_DRIVE_CERT (SCSI 0xA3/0xA4) ---\n");

    uint8_t cert[224];
    memset(cert, 0, sizeof(cert));
    int cert_ok = -1;

    int pass_fd = find_pass_device();
    if (pass_fd < 0) {
        printf("  SKIPPED\n");
    } else {
        /* 2a: REPORT KEY — send nonce to drive */
        printf("\n  [2a] REPORT KEY (0xA3) -> drive\n");
        uint8_t scsi_buf[256];
        memset(scsi_buf, 0, sizeof(scsi_buf));
        scsi_buf[1] = 0x12;
        memcpy(scsi_buf + 4, nonce, 16);

        uint8_t cdb_a3[12] = {0};
        cdb_a3[0]  = 0xA3;
        cdb_a3[7]  = 0xE0;
        cdb_a3[9]  = 0x14;
        cdb_a3[10] = 0x2A;

#ifdef VERBOSE
        printf("  CDB: ");
        for (int i = 0; i < 12; i++) printf("%02x ", cdb_a3[i]);
        printf("\n  data out (20 bytes):\n");
        hexdump(scsi_buf, 20);
#endif

        int r = scsi_cmd(pass_fd, cdb_a3, 12, scsi_buf, 20, CAM_DIR_OUT);
        printf("  result: %s\n", r == 0 ? "OK" : "FAILED");

        /* 2b: SEND KEY — receive cert from drive */
        printf("\n  [2b] SEND KEY (0xA4) <- drive\n");
        memset(scsi_buf, 0, sizeof(scsi_buf));

        uint8_t cdb_a4[12] = {0};
        cdb_a4[0]  = 0xA4;
        cdb_a4[7]  = 0xE0;
        cdb_a4[9]  = 0xE4;
        cdb_a4[10] = 0x2A;

#ifdef VERBOSE
        printf("  CDB: ");
        for (int i = 0; i < 12; i++) printf("%02x ", cdb_a4[i]);
        printf("\n");
#endif

        r = scsi_cmd(pass_fd, cdb_a4, 12, scsi_buf, 228, CAM_DIR_IN);
        printf("  result: %s\n", r == 0 ? "OK" : "FAILED");

        if (r == 0) {
            printf("  header: %02x %02x %02x %02x (expect [1]=0xE2)\n",
                   scsi_buf[0], scsi_buf[1], scsi_buf[2], scsi_buf[3]);
            memcpy(cert, scsi_buf + 4, 224);
#ifdef VERBOSE
            printf("  drive cert (224 bytes):\n");
            hexdump(cert, 224);
#endif
            save_file("/data/ddd_dump_cert.bin", cert, 224);
            cert_ok = 0;
        } else {
#ifdef VERBOSE
            printf("  response (first 32 bytes):\n");
            hexdump(scsi_buf, 32);
#endif
        }

        close(pass_fd);
    }

    /* Stage 3: GEN_REGISTER_REQ */
    printf("\n--- Stage 3: GEN_REGISTER_REQ (0xC0284402) ---\n");

    if (cert_ok != 0) {
        printf("  SKIPPED - no cert\n");
    } else {
        uint8_t in_buf[256];
        uint8_t out_buf[512];

        memset(out_buf, 0, sizeof(out_buf));
        memcpy(in_buf, cert, 224);

        printf("  [attempt 1] in=cert(224) out=400\n");
        st = ddd_call(ddd_fd, DDD_GEN_REGISTER, in_buf, 224, out_buf, 400);
        printf("  status: 0x%08x\n", st);

        if (st != 0) {
            printf("\n  [attempt 2] in=cert+nonce(240) out=400\n");
            memcpy(in_buf, cert, 224);
            memcpy(in_buf + 224, nonce, 16);
            memset(out_buf, 0, sizeof(out_buf));
            st = ddd_call(ddd_fd, DDD_GEN_REGISTER, in_buf, 240, out_buf, 400);
            printf("  status: 0x%08x\n", st);
        }

        if (st == 0) {
#ifdef VERBOSE
            printf("  register request blob (400 bytes):\n");
            hexdump(out_buf, 400);
#endif
            save_file("/data/ddd_dump_register_req.bin", out_buf, 400);
        } else {
            printf("  GEN_REGISTER failed\n");
#ifdef VERBOSE
            int any = 0;
            for (int i = 0; i < 400; i++) {
                if (out_buf[i] != 0) { any = 1; break; }
            }
            if (any) {
                printf("  partial output:\n");
                hexdump(out_buf, 400);
            }
#endif
        }
    }

    /* Stage 4: GET_PAIRING_STATUS */
    printf("\n--- Stage 4: GET_PAIRING_STATUS (0xC0284406) ---\n");

    uint8_t status_buf[16];
    memset(status_buf, 0, sizeof(status_buf));

    st = ddd_call(ddd_fd, DDD_GET_STATUS, NULL, 0, status_buf, 4);
    printf("  status: 0x%08x\n", st);
    if (st == 0) {
        uint32_t ps = *(uint32_t *)status_buf;
        const char *names[] = {
            "PAIRED", "PAIRED_TO_ANOTHER", "NOT_PAIRED",
            "REGISTER_INCOMPLETE", "DELETE_INCOMPLETE",
            "FACTORY_PAIRED", "FACTORY_PAIRED_TO_ANOTHER"
        };
        printf("  state: %u", ps);
        if (ps < 7) printf(" (%s)", names[ps]);
        printf("\n");
    }

    if (cert_ok == 0) {
        uint8_t status_in[256];
        memcpy(status_in, cert, 224);
        memcpy(status_in + 224, nonce, 16);
        memset(status_buf, 0, sizeof(status_buf));

        printf("  [with cert+nonce]\n");
        st = ddd_call(ddd_fd, DDD_GET_STATUS, status_in, 240, status_buf, 4);
        printf("  status: 0x%08x\n", st);
        if (st == 0) {
            uint32_t ps = *(uint32_t *)status_buf;
            const char *names[] = {
                "PAIRED", "PAIRED_TO_ANOTHER", "NOT_PAIRED",
                "REGISTER_INCOMPLETE", "DELETE_INCOMPLETE",
                "FACTORY_PAIRED", "FACTORY_PAIRED_TO_ANOTHER"
            };
            printf("  state: %u", ps);
            if (ps < 7) printf(" (%s)", names[ps]);
            printf("\n");
        }
    }

    printf("\n=== done ===\n");

    close(ddd_fd);
    notify("ddd_pair_dump done");
    return 0;
}
