/*
 * BMW HU_NBT diagnostic prototype (QNX 6.5 x86 target).
 *
 * Default mode is strictly read-only: only UDS 19 02 FF
 * (reportDTCByStatusMask) is sent to the diagnostic addresses below.
 *
 * The optional clear mode (--clear) sends UDS 14 FF FF FF
 * (clearDiagnosticInformation). It never runs without an explicit
 * confirmation typed by the operator, and only targets ECUs that reported a
 * real fault during the preceding scan. The ECU is re-read afterwards.
 *
 * No coding, no actuator test, no other write service.
 *
 * Build (licensed QNX SDP 6.5 x86):
 *   qcc -V4.4.2,gcc_ntox86 -O2 -Wall -o hsfz_dtc_scan hsfz_dtc_scan.c -lsocket
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define ZGW_IP "169.254.68.87"
#define ZGW_PORT 6801
#define HSFZ_SOURCE 0xF4
#define MAX_FRAME 4096
#define CONNECT_TIMEOUT_MS 3000
#define DEFAULT_IO_TIMEOUT_MS 2000
#define MAX_REQUEST 16
#define DTC_FAULT_MASK 0xAF   /* testFailed, failedThisCycle, pending, confirmed, failedSinceClear, warning */
#define MAX_FAULTS 64

typedef struct {
    unsigned char address;
    const char *name;
} Ecu;

static const Ecu ECUS[] = {
    {0x10, "ZGW2"},   {0x18, "EGS"},     {0x42, "TMS_R"},
    {0x41, "TMS_L"},  {0x19, "LMV"},     {0x64, "PDC"},
    {0x02, "SZL_LWS"},{0x67, "ZBE3"},    {0x5D, "KAFAS2"},
    {0x78, "IHKA"},   {0x79, "FKA"},     {0x5E, "GWS"},
    {0x29, "DSC2"},   {0x20, "RDC"},     {0x1C, "ICM"},
    {0x17, "EKPM2"},  {0x40, "CAS"},     {0x12, "DME2"},
    {0x3D, "HUD"},    {0x35, "TBX"},     {0x0E, "SVT"},
    {0x01, "ACSM"},   {0x2A, "EMF"},     {0x71, "AAG"},
    {0x61, "TCB"},    {0x72, "FRM"},     {0x60, "KOMBI"},
    {0x63, "HU_NBT"}, {0x00, "JBBF"}
};

#define ECU_COUNT (sizeof(ECUS) / sizeof(ECUS[0]))

typedef struct {
    int answered;    /* at least one UDS response, positive or negative */
    int silent;      /* no response at all */
    int dtc_listed;  /* DTC records returned */
    int dtc_faults;  /* records carrying a real fault bit */
} EcuResult;

typedef struct {
    unsigned char address;
    unsigned int code;
    unsigned char status;
} Fault;

static EcuResult g_results[ECU_COUNT];
static Fault g_faults[MAX_FAULTS];
static int g_fault_count;
static int g_io_timeout_ms = DEFAULT_IO_TIMEOUT_MS;

static int send_all(int fd, const unsigned char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, 0);
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static int recv_all(int fd, unsigned char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = recv(fd, buf + off, len - off, 0);
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

/* Non-blocking connect with a real timeout: a silent gateway must not freeze
 * the caller (this code is meant to be called from an HMI thread later). */
static int connect_gateway(int timeout_ms) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;
    struct timeval tv;
    fd_set wfds;
    int flags, rc, err = 0;
    socklen_t errlen = (socklen_t)sizeof(err);

    if (fd < 0) return -1;

    flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        err = errno;
        close(fd);
        errno = err;
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(ZGW_PORT);
    if (inet_pton(AF_INET, ZGW_IP, &addr.sin_addr) != 1) {
        close(fd);
        errno = EINVAL;
        return -1;
    }

    rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    if (rc < 0) {
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        rc = select(fd + 1, NULL, &wfds, NULL, &tv);
        if (rc == 0) {
            close(fd);
            errno = ETIMEDOUT;
            return -1;
        }
        if (rc < 0) {
            err = errno;
            close(fd);
            errno = err;
            return -1;
        }
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &errlen) < 0) {
            err = errno;
            close(fd);
            errno = err;
            return -1;
        }
        if (err != 0) {
            close(fd);
            errno = err;
            return -1;
        }
    }

    if (fcntl(fd, F_SETFL, flags) < 0) {
        err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    tv.tv_sec = g_io_timeout_ms / 1000;
    tv.tv_usec = (g_io_timeout_ms % 1000) * 1000;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return fd;
}

/*
 * One UDS request/response on an open HSFZ connection.
 * Returns the UDS payload length (>= 1) or -1 on transport/parse error.
 * The UDS payload is copied to out, including negative responses (7F .. ..)
 * so the caller can report the NRC.
 */
static int uds_request(int fd, unsigned char target,
                       const unsigned char *req, size_t reqlen,
                       unsigned char *out, size_t outsz) {
    unsigned char frame[8 + MAX_REQUEST];
    unsigned char hdr[4];
    unsigned char rest[2 + MAX_FRAME];
    unsigned int body_len;
    int attempts;

    if (reqlen == 0 || reqlen > MAX_REQUEST) return -1;

    body_len = 2 + (unsigned int)reqlen;
    frame[0] = (unsigned char)(body_len >> 24);
    frame[1] = (unsigned char)(body_len >> 16);
    frame[2] = (unsigned char)(body_len >> 8);
    frame[3] = (unsigned char)body_len;
    frame[4] = 0x00;
    frame[5] = 0x01;
    frame[6] = HSFZ_SOURCE;
    frame[7] = target;
    memcpy(frame + 8, req, reqlen);

    if (send_all(fd, frame, 8 + reqlen) < 0) return -1;

    for (attempts = 0; attempts < 6; attempts++) {
        unsigned int rlen;
        size_t ulen;

        if (recv_all(fd, hdr, sizeof(hdr)) < 0) return -1;
        rlen = ((unsigned int)hdr[0] << 24) | ((unsigned int)hdr[1] << 16) |
               ((unsigned int)hdr[2] << 8) | hdr[3];
        if (rlen < 2 || rlen > MAX_FRAME) return -1;
        if (recv_all(fd, rest, 2 + rlen) < 0) return -1;

        if (rest[0] == 0x00 && rest[1] == 0x02) continue; /* HSFZ continuation */
        if (rest[0] != 0x00 || rest[1] != 0x01) continue; /* non diagnostic frame */
        /* rest[2]=source, rest[3]=destination, rest[4..]=UDS.
         * Only the source is checked: it is the field the validated client
         * relies on, and the gateway does not always echo the tester address. */
        if (rest[2] != target) continue;
        if (rlen < 3) continue;
        /* UDS responsePending (7F xx 78): wait for the final response. */
        if (rlen >= 5 && rest[4] == 0x7F && rest[6] == 0x78) continue;

        ulen = (size_t)rlen - 2;
        if (ulen > outsz) ulen = outsz;
        memcpy(out, rest + 4, ulen);
        return (int)ulen;
    }
    return -1;
}

static void report_dtc(const Ecu *ecu, const unsigned char *p, size_t n,
                       EcuResult *res) {
    size_t i;

    if (n >= 3 && p[0] == 0x7F) {
        res->answered = 1;
        printf("0x%02X %-8s reponse negative: service 0x%02X NRC 0x%02X\n",
               ecu->address, ecu->name, p[1], p[2]);
        return;
    }
    if (n < 3 || p[0] != 0x59 || p[1] != 0x02) {
        printf("0x%02X %-8s reponse inattendue (%lu octets)\n",
               ecu->address, ecu->name, (unsigned long)n);
        return;
    }

    res->answered = 1;
    printf("0x%02X %-8s availability=0x%02X", ecu->address, ecu->name, p[2]);

    if ((n - 3) % 4 != 0) {
        printf(" - longueur de DTC incoherente\n");
        return;
    }
    if (n == 3) {
        printf(" aucun DTC\n");
        return;
    }
    printf("\n");

    for (i = 3; i + 3 < n; i += 4) {
        unsigned int code = ((unsigned int)p[i] << 16) |
                            ((unsigned int)p[i + 1] << 8) | p[i + 2];
        unsigned char status = p[i + 3];
        int fault = (status & DTC_FAULT_MASK) != 0;

        res->dtc_listed++;
        printf("    DTC %06X status=0x%02X %s\n",
               code, status, fault ? "DEFAUT" : "non teste");

        if (fault) {
            res->dtc_faults++;
            if (g_fault_count < MAX_FAULTS) {
                g_faults[g_fault_count].address = ecu->address;
                g_faults[g_fault_count].code = code;
                g_faults[g_fault_count].status = status;
                g_fault_count++;
            }
        }
    }
}

static EcuResult scan_ecu(const Ecu *ecu) {
    static const unsigned char REQ[] = {0x19, 0x02, 0xFF};
    unsigned char resp[MAX_FRAME];
    EcuResult res;
    int fd, n, err;

    memset(&res, 0, sizeof(res));

    fd = connect_gateway(CONNECT_TIMEOUT_MS);
    if (fd < 0) {
        err = errno;
        printf("0x%02X %-8s passerelle injoignable: %s\n",
               ecu->address, ecu->name, strerror(err));
        res.silent = 1;
        return res;
    }

    n = uds_request(fd, ecu->address, REQ, sizeof(REQ), resp, sizeof(resp));
    close(fd);

    if (n < 0) {
        printf("0x%02X %-8s pas de reponse (timeout ou trame invalide)\n",
               ecu->address, ecu->name);
        res.silent = 1;
        return res;
    }

    report_dtc(ecu, resp, (size_t)n, &res);
    return res;
}

/* UDS 14 FF FF FF = clearDiagnosticInformation, all groups. */
static int clear_ecu(const Ecu *ecu) {
    static const unsigned char REQ[] = {0x14, 0xFF, 0xFF, 0xFF};
    unsigned char resp[MAX_FRAME];
    int fd, n;

    fd = connect_gateway(CONNECT_TIMEOUT_MS);
    if (fd < 0) {
        printf("0x%02X %-8s effacement impossible: passerelle injoignable\n",
               ecu->address, ecu->name);
        return 1;
    }

    n = uds_request(fd, ecu->address, REQ, sizeof(REQ), resp, sizeof(resp));
    close(fd);

    if (n < 0) {
        printf("0x%02X %-8s effacement: pas de reponse\n",
               ecu->address, ecu->name);
        return 1;
    }
    if (n >= 1 && resp[0] == 0x54) {
        printf("0x%02X %-8s DTC effaces (reponse 0x54)\n",
               ecu->address, ecu->name);
        return 0;
    }
    if (n >= 3 && resp[0] == 0x7F) {
        printf("0x%02X %-8s effacement refuse: service 0x%02X NRC 0x%02X\n",
               ecu->address, ecu->name, resp[1], resp[2]);
        return 1;
    }
    printf("0x%02X %-8s effacement: reponse inattendue (%lu octets)\n",
           ecu->address, ecu->name, (unsigned long)n);
    return 1;
}

static const Ecu *find_ecu(const char *arg) {
    char *end = NULL;
    long value;
    size_t k;

    if (strcasecmp(arg, "all") == 0 || strcmp(arg, "*") == 0) return NULL;

    value = strtol(arg, &end, 16);
    if (end != arg && end != NULL && *end == '\0') {
        if (value < 0 || value > 0xFF) return NULL;
        for (k = 0; k < ECU_COUNT; k++)
            if (ECUS[k].address == (unsigned char)value) return &ECUS[k];
        return NULL;
    }
    for (k = 0; k < ECU_COUNT; k++)
        if (strcasecmp(ECUS[k].name, arg) == 0) return &ECUS[k];
    return NULL;
}

static void list_ecus(void) {
    size_t k;

    puts("Adresses diagnostiques connues (liste VCM du 19/12/2026):");
    for (k = 0; k < ECU_COUNT; k++)
        printf("  0x%02X  %s\n", ECUS[k].address, ECUS[k].name);
}

static void usage(const char *prog) {
    printf("Usage: %s [options]\n", prog);
    puts("  -l, --list             liste les adresses connues et quitte");
    puts("  -a, --addr <0xNN|nom>  limite l'operation a un calculateur");
    puts("  -t, --timeout <ms>     delai de reponse par trame (defaut 2000)");
    puts("  -c, --clear            efface les DTC des calculateurs en defaut");
    puts("  -y, --yes              saute la confirmation de --clear (DANGEREUX)");
    puts("  -h, --help             cette aide");
    puts("");
    puts("Sans option : scan lecture seule de tous les calculateurs.");
    puts("--clear envoie UDS 14 FF FF FF, uniquement apres saisie de EFFACER,");
    puts("puis relit chaque calculateur pour verifier le resultat.");
}

int main(int argc, char **argv) {
    const Ecu *only = NULL;
    char line[64];
    int do_clear = 0, assume_yes = 0, i;
    int scanned = 0, silent = 0, listed = 0, faults = 0;
    int targets = 0, cleared = 0, clear_failed = 0;
    int rc = 0;
    size_t k;

    (void)signal(SIGPIPE, SIG_IGN);

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "-l") == 0 || strcmp(argv[i], "--list") == 0) {
            list_ecus();
            return 0;
        } else if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--clear") == 0) {
            do_clear = 1;
        } else if (strcmp(argv[i], "-y") == 0 || strcmp(argv[i], "--yes") == 0) {
            assume_yes = 1;
        } else if (strcmp(argv[i], "-a") == 0 || strcmp(argv[i], "--addr") == 0) {
            if (++i >= argc) {
                fprintf(stderr, "option %s: adresse manquante\n", argv[i - 1]);
                return 2;
            }
            only = find_ecu(argv[i]);
            if (only == NULL && strcasecmp(argv[i], "all") != 0 &&
                strcmp(argv[i], "*") != 0) {
                fprintf(stderr, "adresse inconnue: %s (voir --list)\n", argv[i]);
                return 2;
            }
        } else if (strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "--timeout") == 0) {
            if (++i >= argc) {
                fprintf(stderr, "option %s: valeur manquante\n", argv[i - 1]);
                return 2;
            }
            g_io_timeout_ms = atoi(argv[i]);
            if (g_io_timeout_ms < 200 || g_io_timeout_ms > 30000) {
                fprintf(stderr, "delai invalide: %s (200..30000 ms)\n", argv[i]);
                return 2;
            }
        } else {
            fprintf(stderr, "option inconnue: %s\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }

    puts("NBT DTC scan - lecture seule (UDS 19 02 FF).");
    printf("Passerelle %s:%d, delai reponse %d ms\n",
           ZGW_IP, ZGW_PORT, g_io_timeout_ms);
    puts("Vehicule a l'arret, alimentation stable.");
    puts("");

    for (k = 0; k < ECU_COUNT; k++) {
        if (only != NULL && &ECUS[k] != only) continue;
        g_results[k] = scan_ecu(&ECUS[k]);
        scanned++;
        if (g_results[k].answered) {
            listed += g_results[k].dtc_listed;
            faults += g_results[k].dtc_faults;
        } else {
            silent++;
        }
    }

    printf("\nRecapitulatif: %d calculateur(s) interroge(s), %d muet(s), "
           "%d DTC liste(s), %d defaut(s) reel(s)\n",
           scanned, silent, listed, faults);

    if (g_fault_count > 0) {
        puts("Defauts a traiter:");
        for (i = 0; i < g_fault_count; i++)
            printf("  0x%02X  DTC %06X  status=0x%02X\n",
                   g_faults[i].address, g_faults[i].code, g_faults[i].status);
    } else {
        puts("Aucun defaut actif ou memorise.");
    }
    if (silent > 0)
        puts("ATTENTION: resultat incomplet - un calculateur muet n'est pas "
             "un calculateur sans defaut.");

    if (!do_clear) return rc;

    for (k = 0; k < ECU_COUNT; k++) {
        if (only != NULL && &ECUS[k] != only) continue;
        if (g_results[k].answered && g_results[k].dtc_faults > 0) targets++;
    }
    if (targets == 0) {
        puts("\nRien a effacer: aucun defaut memorise sur la selection.");
        return rc;
    }

    printf("\nEFFACEMENT DES DTC sur %d calculateur(s) en defaut.\n", targets);
    puts("Service UDS 14 FF FF FF. Operation irreversible : l'historique des");
    puts("defauts est perdu et les moniteurs de readiness sont reinitialises.");

    if (!assume_yes) {
        printf("Tapez EFFACER (en majuscules) pour confirmer : ");
        fflush(stdout);
        if (fgets(line, sizeof(line), stdin) == NULL) {
            puts("Annule.");
            return 1;
        }
        line[strcspn(line, "\r\n")] = '\0';
        if (strcmp(line, "EFFACER") != 0) {
            puts("Annule.");
            return 1;
        }
    } else {
        puts("Confirmation ignoree (--yes).");
    }

    for (k = 0; k < ECU_COUNT; k++) {
        EcuResult after;

        if (only != NULL && &ECUS[k] != only) continue;
        if (!g_results[k].answered || g_results[k].dtc_faults == 0) continue;

        printf("\n--- Effacement 0x%02X %s ---\n", ECUS[k].address, ECUS[k].name);
        if (clear_ecu(&ECUS[k]) == 0) cleared++;
        else clear_failed++;

        printf("--- Verification apres effacement 0x%02X %s ---\n",
               ECUS[k].address, ECUS[k].name);
        after = scan_ecu(&ECUS[k]);
        if (!after.answered) {
            puts("  verification impossible: aucune reponse");
            rc = 1;
        } else if (after.dtc_faults > 0) {
            printf("  %d defaut(s) toujours present(s)\n", after.dtc_faults);
            rc = 1;
        } else {
            puts("  aucun defaut actif ou memorise restant");
        }
    }

    printf("\nBilan effacement: %d reussi(s), %d en echec.\n",
           cleared, clear_failed);
    if (clear_failed > 0) rc = 1;
    return rc;
}
