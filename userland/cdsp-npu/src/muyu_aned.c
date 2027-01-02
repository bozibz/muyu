/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Fail-closed ANE service boundary. Model execution is added behind this
 * endpoint after MIL lowering and the numerical gate are wired in. */
#include "muyu_npud.h"
#include "muyu_compute.h"
#include "muyu_aned_gate.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define DEFAULT_SOCK "/var/run/muyu-aned.sock"
#define LINE_MAX_BYTES 256u
static volatile sig_atomic_t g_stop;
static void on_signal(int sig) { (void)sig; g_stop = 1; }

static int write_all(int fd, const char *p, size_t n)
{
    size_t off = 0u;
    while (off < n) {
        ssize_t w = write(fd, p + off, n - off);
        if (w < 0) { if (errno == EINTR) continue; return -errno; }
        if (w == 0) return -EPIPE;
        off += (size_t)w;
    }
    return 0;
}

static int listener_for(const char *path)
{
    if (!path || !*path || strlen(path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) return -ENAMETOOLONG;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
    (void)unlink(path);
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) { int e = -errno; close(fd); return e; }
    (void)chmod(path, 0660);
    if (listen(fd, 16) != 0) { int e = -errno; close(fd); (void)unlink(path); return e; }
    return fd;
}

static void serve_one(int fd, const char *npud_path)
{
    char req[LINE_MAX_BYTES];
    ssize_t n = read(fd, req, sizeof(req) - 1u);
    if (n <= 0) return;
    req[n] = '\0';
    char *nl = strchr(req, '\n');
    if (nl) *nl = '\0';

    muyu_npud_client_t *cli = NULL;
    muyu_npud_hello_resp_t hello;
    memset(&hello, 0, sizeof(hello));
    int conn_rc = muyu_npud_client_connect(npud_path, "muyu-aned", &cli, &hello);
    MuyuCdspStatus st;
    memset(&st, 0, sizeof(st));
    int status_rc = conn_rc;
    if (conn_rc == 0) status_rc = muyu_npud_client_get_status(cli, &st);
    int ready = (status_rc == 0 && st.boot_state == MuyuCdspBootReady) ? 1 : 0;
    char out[512];
    if (strcmp(req, "STATUS") == 0) {
        snprintf(out, sizeof(out), "ANED/1 STATUS ready=%d npud=%d boot=%u flags=0x%08x\n",
                 ready, conn_rc == 0 ? 1 : 0, st.boot_state, st.flags);
    } else if (strcmp(req, "CAPS") == 0) {
        int hmx = (status_rc == 0 && (st.flags & MUYU_CDSP_STATUS_FLAG_HMX_PRESENT)) ? 1 : 0;
        int coherent = (status_rc == 0 && (st.flags & MUYU_CDSP_STATUS_FLAG_DMA_COHERENT)) ? 1 : 0;
        snprintf(out, sizeof(out), "ANED/1 CAPS hmx=%d vtcm=%llu coherent=%d\n", hmx,
                 (unsigned long long)(status_rc == 0 ? st.vtcm_size_bytes : 0u), coherent);
    } else if (strcmp(req, "PING") == 0) {
        snprintf(out, sizeof(out), "ANED/1 PONG ready=%d\n", ready);
    } else if (strcmp(req, "SELFTEST") == 0) {
        const char *module = getenv("MUYU_ANE_COMPUTE_MODULE");
        if (!module || !*module) module = "/var/db/muyu-npu/libmuyu_vector.so";
        char gate_path[256];
        const char *configured_gate = getenv("MUYU_ANE_GATE_TSV");
        snprintf(gate_path, sizeof(gate_path), "%s", configured_gate && *configured_gate
                 ? configured_gate : "/var/db/muyu-ane/gate_status.tsv");
        char decision[32];
        int used_npu = 0;
        unsigned long long calls = 0u;
        int rc = ready ? muyu_aned_gate_selftest(module, gate_path, decision, sizeof(decision),
                                                  &used_npu, &calls) : -ENODEV;
        snprintf(out, sizeof(out), "ANED/1 SELFTEST ok=%d rc=%d decision=%s used_npu=%d hmx_calls=%llu\n",
                 rc == 0 && used_npu, rc, rc == 0 ? decision : "UNAVAILABLE", used_npu,
                 calls);
    } else {
        snprintf(out, sizeof(out), "ANED/1 ERROR unsupported\n");
    }
    (void)write_all(fd, out, strlen(out));
    if (cli) muyu_npud_client_close(cli);
}

int main(int argc, char **argv)
{
    const char *sock = DEFAULT_SOCK;
    const char *npud = MUYU_NPUD_DEFAULT_SOCK_PATH;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) sock = argv[++i];
        else if (strcmp(argv[i], "--npud-socket") == 0 && i + 1 < argc) npud = argv[++i];
        else if (strcmp(argv[i], "--help") == 0) { puts("usage: muyu-aned [--socket PATH] [--npud-socket PATH]"); return 0; }
        else { fprintf(stderr, "muyu-aned: unknown option: %s\n", argv[i]); return 2; }
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGINT, &sa, NULL);
    int listener = listener_for(sock);
    if (listener < 0) { fprintf(stderr, "muyu-aned: listen failed: %s\n", strerror(-listener)); return 1; }
    while (!g_stop) {
        int fd = accept(listener, NULL, NULL);
        if (fd < 0) { if (errno == EINTR) continue; break; }
        serve_one(fd, npud);
        close(fd);
    }
    close(listener);
    (void)unlink(sock);
    return 0;
}
