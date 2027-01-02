/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * cdsp_npu_host.cpp: Offline ASan+UBSan host verification suite for
 * userland/cdsp-npu (libcdsprpc, muyu-npud, MuyuAneGate, muyu_npu_graph).
 */
#include "muyu_ane_gate.h"
#include "muyu_cdsprpc.h"
#include "muyu_npu_graph.h"
#include "muyu_npu_probe.h"
#include "muyu_npud.h"

#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <errno.h>
#include <limits>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            std::abort();                                                             \
        }                                                                             \
    } while (0)

namespace {

int xor_invoke_cb(void *cb_ctx, const MuyuCdspInvokeIn *in,
                  void *const *arg_ptrs, int32_t *out_dsp_ret)
{
    auto *counter = static_cast<std::atomic<uint64_t> *>(cb_ctx);
    if (counter) counter->fetch_add(1u, std::memory_order_relaxed);

    const uint32_t n_in  = MUYU_RPC_SC_INBUFS(in->sc);
    const uint32_t n_out = MUYU_RPC_SC_OUTBUFS(in->sc);
    if (n_in >= 1u && n_out >= 1u && arg_ptrs[0] && arg_ptrs[n_in]) {
        const size_t len = static_cast<size_t>(
            (in->args[0].length < in->args[n_in].length) ? in->args[0].length : in->args[n_in].length);
        const auto *src = static_cast<const uint8_t *>(arg_ptrs[0]);
        auto *dst       = static_cast<uint8_t *>(arg_ptrs[n_in]);
        for (size_t i = 0u; i < len; ++i) {
            dst[i] = static_cast<uint8_t>(src[i] ^ 0x5Au);
        }
    }
    /* If a second input arg is a mapped DMA buffer, stamp its first byte with 0xCC */
    if (n_in >= 2u && in->args[1].buf_id != 0u && arg_ptrs[1] && in->args[1].length >= 4u) {
        static_cast<uint8_t *>(arg_ptrs[1])[0] = 0xCCu;
    }
    if (out_dsp_ret) *out_dsp_ret = 0;
    return 0;
}

std::vector<uint8_t> pack_f32(const std::vector<float> &vals)
{
    std::vector<uint8_t> raw(vals.size() * sizeof(float));
    std::memcpy(raw.data(), vals.data(), raw.size());
    return raw;
}

std::vector<uint8_t> pack_f16_strided(const std::vector<float> &vals,
                                      uint32_t rows, uint32_t cols, uint32_t stride_bytes)
{
    CHECK(vals.size() == static_cast<size_t>(rows) * cols);
    std::vector<uint8_t> raw(static_cast<size_t>(rows) * stride_bytes, 0xA5u);
    for (uint32_t r = 0u; r < rows; ++r) {
        for (uint32_t c = 0u; c < cols; ++c) {
            const uint16_t h = muyu_ane::f32_to_f16_bits(vals[r * cols + c]);
            std::memcpy(raw.data() + static_cast<size_t>(r) * stride_bytes + c * 2u, &h, sizeof(h));
        }
    }
    return raw;
}

void test_libcdsprpc_init_mmap_invoke_fault()
{
    std::atomic<uint64_t> cb_calls{0u};
    muyu_cdsp_mock_config_t mcfg{};
    mcfg.boot_state      = MuyuCdspBootReady;
    mcfg.status_flags    = 0u; /* unconfigured board first */
    mcfg.max_contexts    = 4u;
    mcfg.max_buffers     = 32u;
    mcfg.vtcm_size_bytes = 0u;
    mcfg.invoke_cb       = xor_invoke_cb;
    mcfg.invoke_cb_ctx   = &cb_calls;

    muyu_cdsp_mock_t *mock = muyu_cdsp_mock_create(&mcfg);
    CHECK(mock != nullptr);

    const uint8_t fake_shell[64] = { 0x7Fu, 'E', 'L', 'F', 1u, 2u, 3u, 4u };

    muyu_cdsp_session_config_t scfg{};
    scfg.pd_mode     = MuyuCdspPdUser;
    scfg.unsigned_pd = true;
    scfg.shell_bytes = fake_shell;
    scfg.shell_len   = sizeof(fake_shell);
    scfg.transport   = muyu_cdsp_mock_transport(mock);
    std::snprintf(scfg.comm, sizeof(scfg.comm), "host-test");

    /* 1. Unconfigured board fails closed */
    muyu_cdsp_session_t *sess = nullptr;
    CHECK(muyu_cdsp_open(&scfg, &sess) == -ENODEV);
    CHECK(sess == nullptr);

    /* 2. Not-ready boot state fails */
    muyu_cdsp_mock_set_status_flags(
        mock, MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED | MUYU_CDSP_STATUS_FLAG_GLINK_UP);
    muyu_cdsp_mock_set_boot_state(mock, MuyuCdspBootPasAuth, 0);
    CHECK(muyu_cdsp_open(&scfg, &sess) == -EBUSY);

    /* 3. Faulted boot state fails */
    muyu_cdsp_mock_set_boot_state(mock, MuyuCdspBootFaulted, -16);
    CHECK(muyu_cdsp_open(&scfg, &sess) == -EIO);

    /* 4. Ready board, missing shell for UserPD fails closed */
    muyu_cdsp_mock_set_boot_state(mock, MuyuCdspBootReady, 0);
    muyu_cdsp_session_config_t no_shell_cfg = scfg;
    no_shell_cfg.shell_bytes = nullptr;
    no_shell_cfg.shell_len   = 0u;
    no_shell_cfg.shell_path  = nullptr;
    CHECK(muyu_cdsp_open(&no_shell_cfg, &sess) == -ENOENT);

    /* 5. RootPD attach works without shell */
    muyu_cdsp_session_config_t root_cfg{};
    root_cfg.pd_mode   = MuyuCdspPdRoot;
    root_cfg.transport = muyu_cdsp_mock_transport(mock);
    muyu_cdsp_session_t *root_sess = nullptr;
    CHECK(muyu_cdsp_open(&root_cfg, &root_sess) == 0);
    CHECK(root_sess != nullptr);
    CHECK(muyu_cdsp_session_ctx_id(root_sess) != 0u);
    muyu_cdsp_close(root_sess);

    // Inject an unsent listener submission and a DSP reply with the same
    // numeric value. Only the former may retry the callback acknowledgement.
    {
        auto ops = *scfg.transport;
        auto config = scfg;
        config.transport = &ops;
        muyu_cdsp_session_t *probe = nullptr;
        CHECK(muyu_cdsp_open(&config, &probe) == 0);
        auto original = ops.call;
        static unsigned attempts;
        attempts = 0;
        ops.call = [](void *, void *, uint32_t selector, const void *, size_t, void *buf, size_t *size) {
            CHECK(selector == MuyuCdspMethodInvoke && *size == sizeof(MuyuCdspInvokeOut));
            auto *out = static_cast<MuyuCdspInvokeOut *>(buf);
            out->status = attempts++ == 0 ? -11 : 0;
            out->dsp_ret = -11;
            out->tx_ctx = 17;
            return 0;
        };
        uint64_t listener, remote, l0, r0;
        muyu_cdsp_retry_counts(&l0, &r0);
        muyu_cdsp_request_t request{};
        uint8_t data[8]{};
        CHECK(muyu_cdsp_listener_next(probe, 0, 0, nullptr, 0, &request, data, sizeof(data), 1000) == -11);
        CHECK(attempts == 2);
        muyu_cdsp_retry_counts(&listener, &remote);
        CHECK(listener == l0 + 1 && remote == r0);
        attempts = 0;
        muyu_cdsp_invoke_result_t result{};
        CHECK(muyu_cdsp_invoke(probe, MUYU_RPC_HANDLE_REMOTECTL, 0, nullptr, 1000, &result) == 0);
        CHECK(attempts == 2 && result.status == 0 && result.dsp_ret == -11);
        muyu_cdsp_retry_counts(&listener, &remote);
        CHECK(listener == l0 + 1 && remote == r0 + 1);
        ops.call = original;
        muyu_cdsp_close(probe);
    }

    /* 6. UserPD create succeeds with shell */
    CHECK(muyu_cdsp_open(&scfg, &sess) == 0);
    CHECK(sess != nullptr);
    CHECK(!muyu_cdsp_session_is_faulted(sess));

    MuyuCdspStatus st{};
    CHECK(muyu_cdsp_get_status(sess, &st) == 0);
    CHECK(st.abi_version == MUYU_CDSP_ABI_VERSION);
    CHECK(st.active_contexts == 1u);

    /* 7. mmap validation & allocation (4K, 2M, IMPORT_USER, DSP_ONLY) */
    muyu_cdsp_buf_t b_bad{};
    CHECK(muyu_cdsp_mmap(sess, 0u, 0u, 0u, nullptr, &b_bad) == -EINVAL);
    CHECK(muyu_cdsp_mmap(sess, 4096u, 0u, 123u, nullptr, &b_bad) == -EINVAL);
    CHECK(muyu_cdsp_mmap(sess, 4096u, MUYU_CDSP_MEM_FLAG_IMPORT_USER, 0u, nullptr, &b_bad) == -EINVAL);

    muyu_cdsp_buf_t b1{};
    CHECK(muyu_cdsp_mmap(sess, 5000u, MUYU_CDSP_MEM_FLAG_CONTIG, 0u, nullptr, &b1) == 0);
    CHECK(b1.buf_id != 0u);
    CHECK(b1.aligned_size == 8192u);
    CHECK(b1.cpu_ptr != nullptr && b1.cpu_mapped);
    CHECK((b1.dsp_iova >> 32) == muyu_cdsp_session_cb_reg(sess));

    muyu_cdsp_buf_t b2{};
    CHECK(muyu_cdsp_mmap(sess, 1024u, MUYU_CDSP_MEM_FLAG_DSP_ONLY, 2u * 1024u * 1024u, nullptr, &b2) == 0);
    CHECK(b2.aligned_size == 2u * 1024u * 1024u);
    CHECK(b2.cpu_ptr == nullptr && !b2.cpu_mapped);

    alignas(64) uint8_t user_mem[4096];
    std::memset(user_mem, 0x11, sizeof(user_mem));
    muyu_cdsp_buf_t b_imp{};
    CHECK(muyu_cdsp_mmap(sess, sizeof(user_mem), MUYU_CDSP_MEM_FLAG_IMPORT_USER, 0u, user_mem, &b_imp) == 0);
    CHECK(b_imp.cpu_ptr == user_mem && !b_imp.cpu_mapped);

    /* 8. Invoke with inline + mapped DMA buffer args */
    uint8_t in_bytes[16];
    uint8_t out_bytes[16];
    for (size_t i = 0u; i < sizeof(in_bytes); ++i) in_bytes[i] = static_cast<uint8_t>(i + 1u);
    std::memset(out_bytes, 0, sizeof(out_bytes));

    muyu_cdsp_arg_t args[3]{};
    args[0].ptr    = in_bytes;
    args[0].len    = sizeof(in_bytes);
    args[1].buf_id = b1.buf_id;
    args[1].offset = 64u;
    args[1].len    = 128u;
    args[2].ptr    = out_bytes;
    args[2].len    = sizeof(out_bytes);

    muyu_cdsp_invoke_result_t ires{};
    const uint32_t sc = MUYU_RPC_SCALARS_MAKE(1u, 2u, 1u);
    CHECK(muyu_cdsp_invoke(sess, 42u, sc, args, 1000u, &ires) == 0);
    CHECK(ires.status == 0 && ires.dsp_ret == 0 && ires.tx_ctx != 0u);
    for (size_t i = 0u; i < sizeof(in_bytes); ++i) {
        CHECK(out_bytes[i] == static_cast<uint8_t>(in_bytes[i] ^ 0x5Au));
    }
    CHECK(static_cast<uint8_t *>(b1.cpu_ptr)[64] == 0xCCu);

    /* Out-of-bounds offset+len on mapped buffer fails */
    muyu_cdsp_arg_t bad_args[3] = { args[0], args[1], args[2] };
    bad_args[1].offset = 8192u;
    bad_args[1].len    = 16u;
    CHECK(muyu_cdsp_invoke(sess, 42u, sc, bad_args, 1000u, &ires) == -EINVAL);

    /* Too many args (>16) fails */
    const uint32_t bad_sc = MUYU_RPC_SCALARS_MAKE(1u, 10u, 10u);
    CHECK(muyu_cdsp_invoke(sess, 42u, bad_sc, args, 1000u, &ires) == -EINVAL);

    /* Injected DSP return error propagates cleanly */
    muyu_cdsp_mock_inject_next_invoke_error(mock, 0, -42);
    CHECK(muyu_cdsp_invoke(sess, 42u, sc, args, 1000u, &ires) == 0);
    CHECK(ires.dsp_ret == -42);

    /* 9. Perf vote toggle */
    CHECK(muyu_cdsp_perf_vote(sess, true, 3u) == 0);
    CHECK(muyu_cdsp_mock_perf_vote_active(mock) == 1u);
    CHECK(muyu_cdsp_perf_vote(sess, false, 0u) == 0);
    CHECK(muyu_cdsp_mock_perf_vote_active(mock) == 0u);

    /* 10. Explicit munmap + double-munmap idempotency */
    CHECK(muyu_cdsp_munmap(sess, &b2) == 0);
    CHECK(b2.buf_id == 0u);
    CHECK(muyu_cdsp_munmap(sess, &b2) == 0);

    /* 11. Mid-session fault marks session faulted and fails fast */
    muyu_cdsp_mock_set_boot_state(mock, MuyuCdspBootFaulted, -110);
    CHECK(muyu_cdsp_invoke(sess, 42u, sc, args, 1000u, &ires) < 0);
    CHECK(muyu_cdsp_session_is_faulted(sess));
    CHECK(muyu_cdsp_invoke(sess, 42u, sc, args, 1000u, &ires) == -EIO);
    CHECK(muyu_cdsp_mmap(sess, 4096u, 0u, 0u, nullptr, &b_bad) == -EIO);
    CHECK(muyu_cdsp_perf_vote(sess, true, 1u) == -EIO);

    MuyuCdspStats stats{};
    CHECK(muyu_cdsp_get_stats(sess, &stats) == 0);
    CHECK(stats.invoke_total >= 3u);
    CHECK(stats.mmap_total == 3u);

    /* 12. Close auto-reaps remaining mapped buffers (b1, b_imp) */
    muyu_cdsp_close(sess);
    muyu_cdsp_mock_get_status(mock, &st);
    CHECK(st.active_contexts == 0u);
    CHECK(st.active_buffers == 0u);
    CHECK(st.mapped_bytes == 0u);

    muyu_cdsp_mock_destroy(mock);
    std::printf("[PASS] libcdsprpc init/mmap/invoke/error/fault suite (callbacks=%llu)\n",
                static_cast<unsigned long long>(cb_calls.load()));
}

void test_muyu_npud_64_client_stress()
{
    std::atomic<uint64_t> dsp_invokes{0u};

    /* max_contexts = 1 STRICTLY enforces that all 64 clients share ONE UserPD */
    muyu_cdsp_mock_config_t mcfg{};
    mcfg.boot_state      = MuyuCdspBootReady;
    mcfg.status_flags    = MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED |
                           MUYU_CDSP_STATUS_FLAG_VPU_GATE_PASSED |
                           MUYU_CDSP_STATUS_FLAG_GLINK_UP |
                           MUYU_CDSP_STATUS_FLAG_MXC_PRESERVED;
    mcfg.max_contexts    = 1u;
    mcfg.max_buffers     = 256u;
    mcfg.vtcm_size_bytes = 0u; /* unverified on SM8635 */
    mcfg.invoke_cb       = xor_invoke_cb;
    mcfg.invoke_cb_ctx   = &dsp_invokes;

    muyu_cdsp_mock_t *mock = muyu_cdsp_mock_create(&mcfg);
    CHECK(mock != nullptr);

    const uint8_t fake_shell[64] = { 0x7Fu, 'E', 'L', 'F' };
    char sock_path[96];
    std::snprintf(sock_path, sizeof(sock_path), "/tmp/muyu-npud-t-%d.sock", static_cast<int>(getpid()));

    muyu_npud_config_t dcfg{};
    dcfg.sock_path               = sock_path;
    dcfg.max_clients             = 64u;
    dcfg.sock_mode               = 0600u;
    dcfg.session_cfg.pd_mode     = MuyuCdspPdUser;
    dcfg.session_cfg.unsigned_pd = true;
    dcfg.session_cfg.shell_bytes = fake_shell;
    dcfg.session_cfg.shell_len   = sizeof(fake_shell);
    dcfg.session_cfg.transport   = muyu_cdsp_mock_transport(mock);
    std::snprintf(dcfg.session_cfg.comm, sizeof(dcfg.session_cfg.comm), "muyu-npud-test");

    muyu_npud_server_t *srv = nullptr;
    CHECK(muyu_npud_start(&dcfg, &srv) == 0);
    CHECK(srv != nullptr);
    CHECK(muyu_cdsp_mock_total_opens(mock) == 1u);

    constexpr uint32_t kNumClients      = 64u;
    constexpr uint32_t kItersPerClient  = 4u;
    std::atomic<uint32_t> failures{0u};
    std::vector<std::thread> workers;
    workers.reserve(kNumClients);

    for (uint32_t cid = 0u; cid < kNumClients; ++cid) {
        workers.emplace_back([&, cid]() {
            char cname[32];
            std::snprintf(cname, sizeof(cname), "stress-%u", cid);

            muyu_npud_client_t *cli = nullptr;
            muyu_npud_hello_resp_t hello{};
            if (muyu_npud_client_connect(sock_path, cname, &cli, &hello) != 0) {
                failures.fetch_add(1u);
                return;
            }
            if (hello.abi_version != MUYU_CDSP_ABI_VERSION || hello.ctx_id == 0u) {
                failures.fetch_add(1u);
                muyu_npud_client_close(cli);
                return;
            }

            muyu_npud_mmap_resp_t mbuf{};
            if (muyu_npud_client_mmap(cli, 8192u, MUYU_CDSP_MEM_FLAG_CONTIG, 0u, &mbuf) != 0 ||
                mbuf.buf_id == 0u || mbuf.aligned_size != 8192u) {
                failures.fetch_add(1u);
                muyu_npud_client_close(cli);
                return;
            }

            if (muyu_npud_client_perf_vote(cli, true, 1u) != 0) {
                failures.fetch_add(1u);
                muyu_npud_client_close(cli);
                return;
            }

            for (uint32_t iter = 0u; iter < kItersPerClient; ++iter) {
                uint32_t in_word  = ((cid + 1u) << 16) | (iter + 1u);
                uint32_t out_word = 0u;
                muyu_cdsp_arg_t args[3]{};
                args[0].ptr    = &in_word;
                args[0].len    = sizeof(in_word);
                args[1].buf_id = mbuf.buf_id;
                args[1].offset = 0u;
                args[1].len    = 64u;
                args[2].ptr    = &out_word;
                args[2].len    = sizeof(out_word);

                muyu_cdsp_invoke_result_t res{};
                const uint32_t sc = MUYU_RPC_SCALARS_MAKE(2u, 2u, 1u);
                if (muyu_npud_client_invoke(cli, 100u + cid, sc, args, 2000u, &res) != 0 ||
                    res.status != 0 || res.dsp_ret != 0 ||
                    out_word != (in_word ^ 0x5A5A5A5Au)) {
                    failures.fetch_add(1u);
                    break;
                }
            }

            /* Even clients clean up explicitly; odd clients disconnect abruptly to test auto-reap */
            if ((cid % 2u) == 0u) {
                if (muyu_npud_client_perf_vote(cli, false, 0u) != 0 ||
                    muyu_npud_client_munmap(cli, mbuf.buf_id) != 0) {
                    failures.fetch_add(1u);
                }
            }
            muyu_npud_client_close(cli);
        });
    }

    for (auto &t : workers) t.join();
    CHECK(failures.load() == 0u);

    /* Wait briefly for server threads of abruptly-closed clients to finish cleanup */
    muyu_npud_stats_t dstats{};
    for (int attempt = 0; attempt < 200; ++attempt) {
        CHECK(muyu_npud_server_get_stats(srv, &dstats) == 0);
        if (dstats.active_clients == 0u) break;
        usleep(10000);
    }

    CHECK(dstats.active_clients == 0u);
    CHECK(dstats.active_bufs == 0u);
    CHECK(dstats.perf_vote_refs == 0u);
    CHECK(dstats.total_clients_served == kNumClients);
    CHECK(dstats.total_invokes == kNumClients * kItersPerClient);
    CHECK(dstats.total_invoke_errs == 0u);
    CHECK(dstats.userpd_opens == 1u);
    CHECK(muyu_cdsp_mock_total_opens(mock) == 1u);
    CHECK(muyu_cdsp_mock_perf_vote_active(mock) == 0u);

    MuyuCdspStatus mst{};
    muyu_cdsp_mock_get_status(mock, &mst);
    CHECK(mst.active_contexts == 1u);
    CHECK(mst.active_buffers == 0u);

    /* Cross-client buffer isolation check */
    muyu_npud_client_t *cli_a = nullptr;
    muyu_npud_client_t *cli_b = nullptr;
    CHECK(muyu_npud_client_connect(sock_path, "iso-a", &cli_a, nullptr) == 0);
    CHECK(muyu_npud_client_connect(sock_path, "iso-b", &cli_b, nullptr) == 0);

    muyu_npud_mmap_resp_t buf_a{};
    CHECK(muyu_npud_client_mmap(cli_a, 4096u, 0u, 0u, &buf_a) == 0);
    /* cli_b cannot munmap or invoke using cli_a's buf_id */
    CHECK(muyu_npud_client_munmap(cli_b, buf_a.buf_id) == -EPERM);
    muyu_cdsp_arg_t bad_arg{};
    bad_arg.buf_id = buf_a.buf_id;
    bad_arg.len    = 64u;
    CHECK(muyu_npud_client_invoke(cli_b, 1u, MUYU_RPC_SCALARS_MAKE(0u, 1u, 0u),
                                  &bad_arg, 1000u, nullptr) == -EPERM);

    MuyuCdspStatus st_via_daemon{};
    CHECK(muyu_npud_client_get_status(cli_a, &st_via_daemon) == 0);
    CHECK(st_via_daemon.active_contexts == 1u);
    CHECK(st_via_daemon.active_buffers == 1u);

    /* Error dsp_ret propagates cleanly to muyu_npud_client_invoke out_res */
    muyu_cdsp_mock_inject_next_invoke_error(mock, -11, -11);
    uint32_t err_in = 1u, err_out = 0u;
    muyu_cdsp_arg_t err_args[2]{};
    err_args[0].ptr = &err_in;  err_args[0].len = sizeof(err_in);
    err_args[1].ptr = &err_out; err_args[1].len = sizeof(err_out);
    muyu_cdsp_invoke_result_t err_res{};
    CHECK(muyu_npud_client_invoke(cli_a, 1u, MUYU_RPC_SCALARS_MAKE(0u, 1u, 1u),
                                  err_args, 1000u, &err_res) == -11);
    CHECK(err_res.status == -11 && err_res.dsp_ret == -11);

    muyu_npud_client_close(cli_a);
    muyu_npud_client_close(cli_b);

    /* Clean shutdown releases single UserPD and removes socket */
    muyu_npud_stop(srv);
    muyu_cdsp_mock_get_status(mock, &mst);
    CHECK(mst.active_contexts == 0u);
    CHECK(mst.active_buffers == 0u);
    struct stat st_sock{};
    CHECK(stat(sock_path, &st_sock) != 0);

    /* Bounded max_clients enforcement test (max_clients = 3) */
    char small_sock[96];
    std::snprintf(small_sock, sizeof(small_sock), "/tmp/muyu-npud-cap-%d.sock", static_cast<int>(getpid()));
    dcfg.sock_path   = small_sock;
    dcfg.max_clients = 3u;
    CHECK(muyu_npud_start(&dcfg, &srv) == 0);

    muyu_npud_client_t *held[3] = { nullptr, nullptr, nullptr };
    for (int i = 0; i < 3; ++i) {
        CHECK(muyu_npud_client_connect(small_sock, "holder", &held[i], nullptr) == 0);
    }
    muyu_npud_client_t *overflow = nullptr;
    int over_rc = muyu_npud_client_connect(small_sock, "overflow", &overflow, nullptr);
    CHECK(over_rc == -EBUSY);
    CHECK(overflow == nullptr);

    CHECK(muyu_npud_server_get_stats(srv, &dstats) == 0);
    CHECK(dstats.rejected_clients >= 1u);

    for (int i = 0; i < 3; ++i) muyu_npud_client_close(held[i]);
    muyu_npud_stop(srv);

    muyu_cdsp_mock_get_status(mock, &mst);
    CHECK(mst.active_contexts == 0u);
    CHECK(mst.active_buffers == 0u);
    muyu_cdsp_mock_destroy(mock);

    std::printf("[PASS] muyu-npud 64-client stress + isolation + bounded slots (dsp_invokes=%llu)\n",
                static_cast<unsigned long long>(dsp_invokes.load()));
}

void test_muyu_npud_perf_vote_concurrency_and_rollback()
{
    muyu_cdsp_mock_config_t mcfg{};
    mcfg.boot_state   = MuyuCdspBootReady;
    mcfg.status_flags = MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED |
                        MUYU_CDSP_STATUS_FLAG_VPU_GATE_PASSED |
                        MUYU_CDSP_STATUS_FLAG_GLINK_UP;
    mcfg.max_contexts = 1u;
    mcfg.max_buffers  = 32u;

    muyu_cdsp_mock_t *mock = muyu_cdsp_mock_create(&mcfg);
    CHECK(mock != nullptr);

    const uint8_t fake_shell[64] = { 0x7Fu, 'E', 'L', 'F' };
    char sock_path[96];
    std::snprintf(sock_path, sizeof(sock_path), "/tmp/muyu-npud-pv-%d.sock", static_cast<int>(getpid()));

    muyu_npud_config_t dcfg{};
    dcfg.sock_path               = sock_path;
    dcfg.max_clients             = 32u;
    dcfg.sock_mode               = 0600u;
    dcfg.session_cfg.pd_mode     = MuyuCdspPdUser;
    dcfg.session_cfg.unsigned_pd = true;
    dcfg.session_cfg.shell_bytes = fake_shell;
    dcfg.session_cfg.shell_len   = sizeof(fake_shell);
    dcfg.session_cfg.transport   = muyu_cdsp_mock_transport(mock);
    std::snprintf(dcfg.session_cfg.comm, sizeof(dcfg.session_cfg.comm), "muyu-npud-pv");

    muyu_npud_server_t *srv = nullptr;
    CHECK(muyu_npud_start(&dcfg, &srv) == 0);

    /* 1. Error rollback: failed DSP perf_vote(true) MUST NOT increment perf_vote_refs or mark slot voted */
    muyu_npud_client_t *cli_a = nullptr;
    CHECK(muyu_npud_client_connect(sock_path, "pv-err", &cli_a, nullptr) == 0);

    muyu_cdsp_mock_set_boot_state(mock, MuyuCdspBootPasAuth, 0); /* returns -EBUSY without faulting */
    CHECK(muyu_npud_client_perf_vote(cli_a, true, 2u) == -EBUSY);
    muyu_npud_stats_t dstats{};
    CHECK(muyu_npud_server_get_stats(srv, &dstats) == 0);
    CHECK(dstats.perf_vote_refs == 0u);
    CHECK(muyu_cdsp_mock_perf_vote_active(mock) == 0u);

    /* Once ready again, retry succeeds and enables DSP perf vote */
    muyu_cdsp_mock_set_boot_state(mock, MuyuCdspBootReady, 0);
    CHECK(muyu_npud_client_perf_vote(cli_a, true, 2u) == 0);
    CHECK(muyu_npud_server_get_stats(srv, &dstats) == 0);
    CHECK(dstats.perf_vote_refs == 1u);
    CHECK(muyu_cdsp_mock_perf_vote_active(mock) == 1u);

    /* Failed DSP perf_vote(false) rolls back (keeps refcount = 1 so client/cleanup can retry) */
    muyu_cdsp_mock_set_boot_state(mock, MuyuCdspBootPasAuth, 0);
    CHECK(muyu_npud_client_perf_vote(cli_a, false, 0u) == -EBUSY);
    CHECK(muyu_npud_server_get_stats(srv, &dstats) == 0);
    CHECK(dstats.perf_vote_refs == 1u);
    CHECK(muyu_cdsp_mock_perf_vote_active(mock) == 1u);

    muyu_cdsp_mock_set_boot_state(mock, MuyuCdspBootReady, 0);
    CHECK(muyu_npud_client_perf_vote(cli_a, false, 0u) == 0);
    CHECK(muyu_npud_server_get_stats(srv, &dstats) == 0);
    CHECK(dstats.perf_vote_refs == 0u);
    CHECK(muyu_cdsp_mock_perf_vote_active(mock) == 0u);

    /* 2. Concurrency serialization: 16 clients rapidly toggling 1->0 / 0->1 while sentinel holds vote */
    constexpr uint32_t kNumToggleClients = 16u;
    constexpr uint32_t kToggleIters      = 40u;
    std::atomic<uint32_t> errs{0u};
    std::vector<std::thread> threads;
    threads.reserve(kNumToggleClients);

    for (uint32_t i = 0u; i < kNumToggleClients; ++i) {
        threads.emplace_back([&, i]() {
            char name[32];
            std::snprintf(name, sizeof(name), "pv-race-%u", i);
            muyu_npud_client_t *c = nullptr;
            if (muyu_npud_client_connect(sock_path, name, &c, nullptr) != 0) {
                errs.fetch_add(1u);
                return;
            }
            for (uint32_t k = 0u; k < kToggleIters; ++k) {
                if (muyu_npud_client_perf_vote(c, true, 1u) != 0 ||
                    muyu_npud_client_perf_vote(c, false, 0u) != 0) {
                    errs.fetch_add(1u);
                    break;
                }
            }
            muyu_npud_client_close(c);
        });
    }

    /* Interleave sentinel enable=true mid-storm and verify DSP perf vote stays ON while held */
    for (uint32_t wave = 0u; wave < 10u; ++wave) {
        CHECK(muyu_npud_client_perf_vote(cli_a, true, 3u) == 0);
        CHECK(muyu_cdsp_mock_perf_vote_active(mock) == 1u);
        CHECK(muyu_npud_client_perf_vote(cli_a, false, 0u) == 0);
    }
    CHECK(muyu_npud_client_perf_vote(cli_a, true, 3u) == 0);

    for (auto &t : threads) t.join();
    CHECK(errs.load() == 0u);

    /* Wait for disconnected racer threads to drain on server */
    for (int attempt = 0; attempt < 200; ++attempt) {
        CHECK(muyu_npud_server_get_stats(srv, &dstats) == 0);
        if (dstats.active_clients == 1u) break;
        usleep(5000);
    }
    /* Invariant: sentinel still holds vote -> refs == 1 AND DSP perf vote MUST still be active (1) */
    CHECK(dstats.perf_vote_refs == 1u);
    CHECK(muyu_cdsp_mock_perf_vote_active(mock) == 1u);

    CHECK(muyu_npud_client_perf_vote(cli_a, false, 0u) == 0);
    CHECK(muyu_npud_server_get_stats(srv, &dstats) == 0);
    CHECK(dstats.perf_vote_refs == 0u);
    CHECK(muyu_cdsp_mock_perf_vote_active(mock) == 0u);

    muyu_npud_client_close(cli_a);
    muyu_npud_stop(srv);
    muyu_cdsp_mock_destroy(mock);
    std::printf("[PASS] muyu-npud perf_vote concurrency & DSP error-rollback suite\n");
}

void test_gate_rounding_and_reference_errors()
{
    using namespace muyu_ane;
    for (unsigned h=0; h<0x7c00; ++h) {
        float a=f16_bits_to_f32(h), b=h==0x7bff ? 65536.f : f16_bits_to_f32(h+1);
        float mid=(a+b)*0.5f;
        for (unsigned sign : {0u,0x8000u}) {
            float scale=sign ? -1.f : 1.f;
            CHECK(f32_to_f16_bits(scale*a)==(h|sign));
            CHECK(f32_to_f16_bits(scale*std::nextafter(mid,a))==(h|sign));
            CHECK(f32_to_f16_bits(scale*mid)==((h+(h&1))|sign));
            CHECK(f32_to_f16_bits(scale*std::nextafter(mid,b))==((h+1)|sign));
        }
    }
    MuyuAneGate::Config cfg;
    cfg.status_tsv_path = "/tmp/muyu-ref-" + std::to_string(getpid()) + ".tsv";
    (void)unlink(cfg.status_tsv_path.c_str());
    MuyuAneGate gate(cfg);
    TensorCompareSpec spec{4,2,2,false,8};
    auto bytes = pack_f16_strided({1,2,3,4},2,2,8);
    auto padded = bytes;
    padded[4]=0; padded[5]=0x7e; // NaN outside the logical output
    auto valid = [&](auto &out,bool *) { out={bytes}; return 0; };
    auto badNpu = [&](auto &out,bool *) { out={bytes}; return -EIO; };
    for (unsigned i=0; i<3; ++i)
        CHECK(gate.evaluate_dual_check("promoted",{bytes},{padded},{spec}).compare.ok);
    CHECK(gate.evaluate_dual_check("demoted",{},{padded},{spec},-EIO).use_cpu_fallback);
    CHECK(gate.lookup("promoted").state==GateDecision::PROMOTED_NPU);
    CHECK(gate.lookup("demoted").state==GateDecision::DEMOTED_CPU);
    for (const std::string name : {"probe","promoted","demoted"}) {
        auto before=gate.lookup(name);
        MuyuAneGate::RunnerFn npu=name=="probe" ? MuyuAneGate::RunnerFn(valid) : MuyuAneGate::RunnerFn(badNpu);
        auto rejected = [&](MuyuAneGate::RunnerFn ref, int status, TensorCompareSpec shape) {
            auto r=gate.execute_with_gate(name,npu,ref,{shape});
            CHECK(r.status==status && !r.used_npu && !r.cpu_fallback && r.outputs.empty());
            CHECK(!r.compare.ok && r.decision==before.state);
            CHECK(gate.lookup(name).pass_cnt==before.pass_cnt);
        };
        for (int i=0;i<3;++i) rejected(badNpu,-EIO,spec); // error left matching bytes
        rejected({},-ENOSYS,spec);
        rejected([](auto &,bool *) { return 0; },-EINVAL,spec);
        rejected([&](auto &out,bool *) { out={bytes,bytes}; return 0; },-EINVAL,spec);
        for (unsigned kind=0; kind<3; ++kind) {
            auto bad=bytes;
            if (!kind) bad.resize(11);
            else {bad[8]=0;bad[9]=kind==1 ? 0x7c : 0x7e;}
            rejected([&](auto &out,bool *) { out={bad}; return 0; },-EINVAL,spec);
            auto d=gate.evaluate_dual_check(name,{bytes},{bad},{spec});
            CHECK(d.status && !d.persisted && !d.use_cpu_fallback && !d.compare.ok);
        }
        auto wrong=spec;
        wrong.row_stride_bytes=3; rejected(valid,-EINVAL,wrong);
        wrong=spec; wrong.logical_rows=3; rejected(valid,-EINVAL,wrong);
        MuyuAneGate reload(cfg);
        CHECK(reload.lookup(name).state==before.state && reload.lookup(name).pass_cnt==before.pass_cnt);
    }
    for (unsigned i=1;i<=3;++i) {
        auto r=gate.execute_with_gate("probe",valid,valid,{spec});
        CHECK(!r.status && r.used_npu && !r.cpu_fallback && gate.lookup("probe").pass_cnt==i);
    }
    CHECK(gate.lookup("probe").state==GateDecision::PROMOTED_NPU);
    auto fallback=gate.execute_with_gate("probe",badNpu,valid,{spec});
    CHECK(!fallback.status && fallback.cpu_fallback && !fallback.used_npu && fallback.outputs[0]==bytes);
    CHECK(gate.execute_with_gate("partial",valid,valid,{spec}).used_npu);
    CHECK(gate.lookup("partial").pass_cnt==1);
    cfg.runtime_fp = "fresh-implementation";
    MuyuAneGate fresh(cfg);
    CHECK(fresh.lookup("partial").pass_cnt==0);
    auto failed=fresh.execute_with_gate("partial",valid,badNpu,{spec});
    CHECK(failed.status==-EIO && failed.outputs.empty() && fresh.lookup("partial").pass_cnt==0);
    (void)unlink(cfg.status_tsv_path.c_str());
    puts("[PASS] all signed FP16 midpoints and invalid CPU references in three gate states");
}

void test_muyu_ane_gate_dualcheck_and_persistence()
{
    char tsv_path[128];
    std::snprintf(tsv_path, sizeof(tsv_path), "/tmp/muyu-ane-gate-%d.tsv", static_cast<int>(getpid()));
    (void)unlink(tsv_path);

    muyu_ane::MuyuAneGate::Config cfg;
    cfg.status_tsv_path                 = tsv_path;
    cfg.runtime_fp                      = "muyu-skel-v1";
    cfg.thresholds.required_probe_passes = 3u;

    const std::vector<float> ref_f32 = { 1.0f, -2.5f, 3.25f, 0.5f, 4.0f, -1.25f, 2.0f, 0.75f };
    const std::vector<float> ok_f32  = { 1.002f, -2.495f, 3.248f, 0.501f, 3.997f, -1.252f, 2.003f, 0.749f };
    const std::vector<float> bad_f32 = { 1.0f, 2.5f, -3.25f, 0.5f, 9.5f, -1.25f, 2.0f, 0.75f };
    std::vector<float> nan_f32       = ref_f32;
    nan_f32[3]                       = std::numeric_limits<float>::quiet_NaN();

    muyu_ane::TensorCompareSpec sp_f32;
    sp_f32.elements = static_cast<uint32_t>(ref_f32.size());
    sp_f32.is_f32   = true;

    {
        muyu_ane::MuyuAneGate gate(cfg);

        /* 1. Matching op promotes after 3 consecutive DualCheck passes */
        for (uint32_t pass = 1u; pass <= 3u; ++pass) {
            auto out = gate.evaluate_dual_check("model_match_f32",
                                                { pack_f32(ok_f32) },
                                                { pack_f32(ref_f32) },
                                                { sp_f32 });
            CHECK(out.compare.ok);
            CHECK(!out.use_cpu_fallback);
            CHECK(out.persisted);
            if (pass < 3u) {
                CHECK(out.decision == muyu_ane::GateDecision::PROBING);
            } else {
                CHECK(out.decision == muyu_ane::GateDecision::PROMOTED_NPU);
            }
        }

        /* 2. Strided FP16 tensor matches and promotes */
        muyu_ane::TensorCompareSpec sp_f16;
        sp_f16.elements         = 8u;
        sp_f16.logical_rows     = 2u;
        sp_f16.logical_w        = 4u;
        sp_f16.is_f32           = false;
        sp_f16.row_stride_bytes = 64u;
        for (uint32_t pass = 0u; pass < 3u; ++pass) {
            auto out = gate.evaluate_dual_check("model_match_f16",
                                                { pack_f16_strided(ok_f32, 2u, 4u, 64u) },
                                                { pack_f16_strided(ref_f32, 2u, 4u, 64u) },
                                                { sp_f16 });
            CHECK(out.compare.ok);
            if (pass == 2u) CHECK(out.decision == muyu_ane::GateDecision::PROMOTED_NPU);
        }

        /* 3. Diverging op immediately demotes to DEMOTED_CPU */
        auto div_out = gate.evaluate_dual_check("model_diverge",
                                                { pack_f32(bad_f32) },
                                                { pack_f32(ref_f32) },
                                                { sp_f32 });
        CHECK(!div_out.compare.ok);
        CHECK(!div_out.compare.has_non_finite);
        CHECK(div_out.decision == muyu_ane::GateDecision::DEMOTED_CPU);
        CHECK(div_out.use_cpu_fallback);
        CHECK(div_out.persisted);

        /* 4. NaN in FP32 immediately demotes to DEMOTED_CPU */
        auto nan_out = gate.evaluate_dual_check("model_nan",
                                                { pack_f32(nan_f32) },
                                                { pack_f32(ref_f32) },
                                                { sp_f32 });
        CHECK(!nan_out.compare.ok);
        CHECK(nan_out.compare.has_non_finite);
        CHECK(nan_out.decision == muyu_ane::GateDecision::DEMOTED_CPU);
        CHECK(nan_out.use_cpu_fallback);

        /* 5. +Inf in FP16 immediately demotes to DEMOTED_CPU */
        std::vector<float> inf_f16_src = ref_f32;
        inf_f16_src[5] = std::numeric_limits<float>::infinity();
        auto inf_out = gate.evaluate_dual_check("model_inf_f16",
                                                { pack_f16_strided(inf_f16_src, 2u, 4u, 64u) },
                                                { pack_f16_strided(ref_f32, 2u, 4u, 64u) },
                                                { sp_f16 });
        CHECK(!inf_out.compare.ok);
        CHECK(inf_out.compare.has_non_finite);
        CHECK(inf_out.decision == muyu_ane::GateDecision::DEMOTED_CPU);

        /* 6. Transient NPU error falls back to CPU without poisoning TSV */
        auto tr_out = gate.evaluate_dual_check("model_transient", {}, { pack_f32(ref_f32) },
                                               { sp_f32 }, -EBUSY, true);
        CHECK(tr_out.use_cpu_fallback);
        CHECK(!tr_out.persisted);
        CHECK(gate.lookup("model_transient").state == muyu_ane::GateDecision::PROBING);
    }

    /* 7. Reload TSV in a fresh MuyuAneGate instance (persistence round-trip) */
    {
        muyu_ane::MuyuAneGate reloaded(cfg);
        auto e_ok  = reloaded.lookup("model_match_f32");
        auto e_f16 = reloaded.lookup("model_match_f16");
        auto e_div = reloaded.lookup("model_diverge");
        auto e_nan = reloaded.lookup("model_nan");

        CHECK(e_ok.state  == muyu_ane::GateDecision::PROMOTED_NPU && e_ok.pass_cnt == 3u);
        CHECK(e_f16.state == muyu_ane::GateDecision::PROMOTED_NPU && e_f16.pass_cnt == 3u);
        CHECK(e_div.state == muyu_ane::GateDecision::DEMOTED_CPU  && e_div.pass_cnt == 0u);
        CHECK(e_nan.state == muyu_ane::GateDecision::DEMOTED_CPU  && e_nan.pass_cnt == 0u);

        /* 8. execute_with_gate end-to-end routing */
        int npu_runs = 0;
        int cpu_runs = 0;
        bool inject_nan = false;

        auto npu_runner = [&](std::vector<std::vector<uint8_t>> &out, bool *transient) -> int {
            ++npu_runs;
            if (transient) *transient = false;
            out = { pack_f32(inject_nan ? nan_f32 : ok_f32) };
            return 0;
        };
        auto cpu_runner = [&](std::vector<std::vector<uint8_t>> &out, bool *transient) -> int {
            ++cpu_runs;
            if (transient) *transient = false;
            out = { pack_f32(ref_f32) };
            return 0;
        };

        /* Already PROMOTED_NPU: executes NPU only (CPU ref skipped!) */
        auto r1 = reloaded.execute_with_gate("model_match_f32", npu_runner, cpu_runner, { sp_f32 });
        CHECK(r1.used_npu && !r1.cpu_fallback);
        CHECK(npu_runs == 1 && cpu_runs == 0);

        /* Already DEMOTED_CPU: executes CPU only (NPU skipped!) */
        auto r2 = reloaded.execute_with_gate("model_diverge", npu_runner, cpu_runner, { sp_f32 });
        CHECK(!r2.used_npu && r2.cpu_fallback);
        CHECK(npu_runs == 1 && cpu_runs == 1);

        /* Runtime NaN on previously promoted model -> auto CPU fallback & demote! */
        inject_nan = true;
        auto r3 = reloaded.execute_with_gate("model_match_f32", npu_runner, cpu_runner, { sp_f32 });
        CHECK(!r3.used_npu && r3.cpu_fallback);
        CHECK(r3.decision == muyu_ane::GateDecision::DEMOTED_CPU);
        CHECK(r3.outputs.size() == 1u && r3.outputs[0] == pack_f32(ref_f32));
        CHECK(reloaded.lookup("model_match_f32").state == muyu_ane::GateDecision::DEMOTED_CPU);
    }

    /* 9. Runtime fingerprint change invalidates stale decisions back to PROBING */
    {
        auto cfg_v2 = cfg;
        cfg_v2.runtime_fp = "muyu-skel-v2";
        muyu_ane::MuyuAneGate upgraded(cfg_v2);
        CHECK(upgraded.lookup("model_match_f16").state == muyu_ane::GateDecision::PROBING);
        CHECK(upgraded.lookup("model_diverge").state   == muyu_ane::GateDecision::PROBING);
    }

    /* 10. Same-process concurrent MuyuAneGate saves never collide on temp filename */
    {
        std::atomic<uint32_t> save_errs{0u};
        std::vector<std::thread> savers;
        for (int i = 0; i < 4; ++i) {
            savers.emplace_back([&, i]() {
                muyu_ane::MuyuAneGate g(cfg);
                std::string hash = "concurrent_model_" + std::to_string(i);
                for (int k = 0; k < 10; ++k) {
                    auto out = g.evaluate_dual_check(hash,
                                                     { pack_f32(ok_f32) },
                                                     { pack_f32(ref_f32) },
                                                     { sp_f32 });
                    if (!out.compare.ok || !out.persisted) {
                        save_errs.fetch_add(1u);
                        break;
                    }
                }
            });
        }
        for (auto &t : savers) t.join();
        CHECK(save_errs.load() == 0u);
    }

    (void)unlink(tsv_path);
    std::printf("[PASS] MuyuAneGate DualCheck + NaN/Inf fallback + TSV round-trip suite\n");
}

void test_muyu_npu_graph_validation_fail_closed()
{
    /* 1. Default SM8635 caps MUST be zero/unverified */
    MuyuHexagonCapabilities def_caps = muyu_hexagon_caps_default_sm8635();
    CHECK(def_caps.board_configured == 0u);
    CHECK(def_caps.vtcm_size_bytes == 0u);
    CHECK(def_caps.hmx_supported == 0u);
    CHECK(def_caps.hexagon_isa_version == 0u);
    CHECK(def_caps.unsigned_pd_shell_verified == 0u);

    /* Minimal valid pure-EXT_BUF graph */
    MuyuNpuGraphHdr hdr{};
    hdr.magic           = MUYU_NPU_GRAPH_MAGIC;
    hdr.version         = MUYU_NPU_GRAPH_VERSION;
    hdr.n_tensors       = 2u;
    hdr.n_ops           = 1u;
    hdr.arena_bytes     = 0u;
    hdr.min_isa_version = 0u;

    MuyuNpuGraphTensor tensors[2]{};
    tensors[0].loc       = MUYU_NPU_TLOC_EXT_BUF;
    tensors[0].dtype     = MUYU_NPU_DTYPE_FP16;
    tensors[0].ext_idx   = 0u;
    tensors[0].byte_size = 4096u;
    tensors[1].loc       = MUYU_NPU_TLOC_EXT_BUF;
    tensors[1].dtype     = MUYU_NPU_DTYPE_FP16;
    tensors[1].ext_idx   = 1u;
    tensors[1].byte_size = 4096u;

    MuyuNpuGraphOp op{};
    op.opcode   = MUYU_NPU_GOP_UNARY_ACT;
    op.act      = MUYU_NPU_ACT_RELU;
    op.n_inputs = 1u;
    op.in[0]    = 0u;
    op.in[1]    = MUYU_NPU_GRAPH_UNUSED_TID;
    op.in[2]    = MUYU_NPU_GRAPH_UNUSED_TID;
    op.in[3]    = MUYU_NPU_GRAPH_UNUSED_TID;
    op.out      = 1u;

    MuyuNpuGraphValidateErr verr{};

    /* Unconfigured board fails closed */
    CHECK(muyu_npu_graph_validate(&hdr, tensors, &op, &def_caps, 2u, &verr) ==
          MUYU_NPU_GRAPH_ERR_UNCONFIGURED_BOARD);

    /* 2. Board configured at runtime, VTCM=0 & HMX=0 (unverified SM8635 state) */
    MuyuCdspStatus st{};
    st.abi_version     = MUYU_CDSP_ABI_VERSION;
    st.boot_state      = MuyuCdspBootReady;
    st.flags           = MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED | MUYU_CDSP_STATUS_FLAG_GLINK_UP;
    st.vtcm_size_bytes = 0u;

    MuyuHexagonCapabilities no_vtcm_caps = muyu_hexagon_caps_from_status(&st, 0u, 0u, 0u);
    CHECK(no_vtcm_caps.board_configured == 1u);
    CHECK(no_vtcm_caps.vtcm_size_bytes == 0u);
    CHECK(no_vtcm_caps.hmx_supported == 0u);

    /* Pure EXT_BUF HVX/scalar graph passes even without VTCM/HMX */
    CHECK(muyu_npu_graph_validate(&hdr, tensors, &op, &no_vtcm_caps, 2u, &verr) == MUYU_NPU_GRAPH_OK);

    /* Graph requesting VTCM fails closed when VTCM is unconfigured (0) */
    MuyuNpuGraphHdr vtcm_hdr = hdr;
    vtcm_hdr.arena_bytes     = 65536u;
    CHECK(muyu_npu_graph_validate(&vtcm_hdr, tensors, &op, &no_vtcm_caps, 2u, &verr) ==
          MUYU_NPU_GRAPH_ERR_VTCM_UNCONFIGURED);

    /* Graph requesting HMX op flag fails closed when HMX is unavailable */
    MuyuNpuGraphOp hmx_op = op;
    hmx_op.opcode         = MUYU_NPU_GOP_GEMM_F16;
    hmx_op.flags          = MUYU_NPU_OP_FLAG_REQUIRE_HMX;
    CHECK(muyu_npu_graph_validate(&hdr, tensors, &hmx_op, &no_vtcm_caps, 2u, &verr) ==
          MUYU_NPU_GRAPH_ERR_HMX_UNAVAILABLE);

    /* Graph with HMX prepacked tensor dtype fails closed when HMX is unavailable */
    MuyuNpuGraphTensor hmx_tensors[2] = { tensors[0], tensors[1] };
    hmx_tensors[0].dtype              = MUYU_NPU_DTYPE_HMX_F16_PREPACK;
    CHECK(muyu_npu_graph_validate(&hdr, hmx_tensors, &op, &no_vtcm_caps, 2u, &verr) ==
          MUYU_NPU_GRAPH_ERR_HMX_UNAVAILABLE);

    /* 3. Runtime-queried VTCM (2 MiB synthetic test value) + HMX enabled */
    st.vtcm_size_bytes = 2ULL * 1024ULL * 1024ULL;
    st.flags          |= MUYU_CDSP_STATUS_FLAG_HMX_PRESENT;
    MuyuHexagonCapabilities full_caps = muyu_hexagon_caps_from_status(&st, 0x73u, 1u, 1u);
    CHECK(full_caps.vtcm_size_bytes == 2ULL * 1024ULL * 1024ULL);
    CHECK(full_caps.hmx_supported == 1u);

    /* Arena exceeding runtime VTCM fails closed */
    MuyuNpuGraphHdr big_hdr = hdr;
    big_hdr.arena_bytes     = 4u * 1024u * 1024u;
    CHECK(muyu_npu_graph_validate(&big_hdr, tensors, &op, &full_caps, 2u, &verr) ==
          MUYU_NPU_GRAPH_ERR_VTCM_OVERFLOW);

    /* Valid VTCM + HMX graph passes */
    MuyuNpuGraphTensor vtcm_tensors[2] = { tensors[0], tensors[1] };
    vtcm_tensors[0].dtype              = MUYU_NPU_DTYPE_HMX_F16_PREPACK;
    vtcm_tensors[1].loc                = MUYU_NPU_TLOC_VTCM_ARENA;
    vtcm_tensors[1].byte_offset        = 4096u;
    vtcm_tensors[1].byte_size          = 8192u;
    vtcm_hdr.arena_bytes               = 65536u;
    vtcm_hdr.min_isa_version           = 0x73u;
    CHECK(muyu_npu_graph_validate(&vtcm_hdr, vtcm_tensors, &hmx_op, &full_caps, 2u, &verr) ==
          MUYU_NPU_GRAPH_OK);

    /* VTCM tensor exceeding arena_bytes fails closed */
    vtcm_tensors[1].byte_offset = 65000u;
    CHECK(muyu_npu_graph_validate(&vtcm_hdr, vtcm_tensors, &hmx_op, &full_caps, 2u, &verr) ==
          MUYU_NPU_GRAPH_ERR_VTCM_OVERFLOW);

    /* Minimum ISA above runtime ISA fails closed */
    vtcm_tensors[1].byte_offset = 4096u;
    vtcm_hdr.min_isa_version    = 0x75u;
    CHECK(muyu_npu_graph_validate(&vtcm_hdr, vtcm_tensors, &hmx_op, &full_caps, 2u, &verr) ==
          MUYU_NPU_GRAPH_ERR_ISA_UNSUPPORTED);

    /* Bad magic & malformed op fail closed */
    MuyuNpuGraphHdr bad_magic = hdr;
    bad_magic.magic           = 0xDEADBEEFu;
    CHECK(muyu_npu_graph_validate(&bad_magic, tensors, &op, &full_caps, 2u, &verr) ==
          MUYU_NPU_GRAPH_ERR_BAD_MAGIC);

    MuyuNpuGraphOp bad_op = op;
    bad_op.in[1]          = 0u; /* unused slot must be MUYU_NPU_GRAPH_UNUSED_TID */
    CHECK(muyu_npu_graph_validate(&hdr, tensors, &bad_op, &full_caps, 2u, &verr) ==
          MUYU_NPU_GRAPH_ERR_BAD_OP);

    std::printf("[PASS] muyu_npu_graph fail-closed capability & bounds validation suite\n");
}

int remotectl_mock_invoke_cb(void *cb_ctx, const MuyuCdspInvokeIn *in,
                             void *const *arg_ptrs, int32_t *out_dsp_ret)
{
    auto *counter = static_cast<std::atomic<uint64_t> *>(cb_ctx);
    if (counter) counter->fetch_add(1u, std::memory_order_relaxed);

    const uint32_t method = MUYU_RPC_SC_METHOD(in->sc);
    const uint32_t n_in   = MUYU_RPC_SC_INBUFS(in->sc);
    const uint32_t n_out  = MUYU_RPC_SC_OUTBUFS(in->sc);

    /* Validate real Qualcomm remotectl_open: handle=0, method=0, SC(0, 2, 2) */
    if (in->handle == MUYU_RPC_HANDLE_REMOTECTL && method == 0u) {
        CHECK(n_in == 2u && n_out == 2u);
        CHECK(arg_ptrs[0] && in->args[0].length == 2u * sizeof(uint32_t));
        CHECK(arg_ptrs[1] && in->args[1].length >= 2u);
        CHECK(arg_ptrs[2] && in->args[2].length == 2u * sizeof(uint32_t));
        CHECK(arg_ptrs[3] && in->args[3].length >= 16u);
        uint32_t hdr[2] = {};
        std::memcpy(hdr, arg_ptrs[0], sizeof(hdr));
        CHECK(hdr[0] == in->args[1].length);
        CHECK(hdr[1] == in->args[3].length);
        const char *uri = static_cast<const char *>(arg_ptrs[1]);
        uint32_t resp[2] = { 0u, 0u };
        if (std::strstr(uri, "missing_skel") != nullptr) {
            resp[0] = 0u;
            resp[1] = static_cast<uint32_t>(-5);
            std::snprintf(static_cast<char *>(arg_ptrs[3]),
                          static_cast<size_t>(in->args[3].length), "skel not found");
        } else {
            resp[0] = 0x5500u + static_cast<uint32_t>(counter ? counter->load() : 1u);
            resp[1] = 0u;
        }
        std::memcpy(arg_ptrs[2], resp, sizeof(resp));
        if (out_dsp_ret) *out_dsp_ret = 0;
        return 0;
    }

    /* Validate real Qualcomm remotectl_close: handle=0, method=1, SC(1, 1, 2) */
    if (in->handle == MUYU_RPC_HANDLE_REMOTECTL && method == 1u) {
        CHECK(n_in == 1u && n_out == 2u);
        CHECK(arg_ptrs[0] && in->args[0].length == 2u * sizeof(uint32_t));
        CHECK(arg_ptrs[1] && in->args[1].length == sizeof(uint32_t));
        uint32_t dlerr = 0u;
        std::memcpy(arg_ptrs[1], &dlerr, sizeof(dlerr));
        if (out_dsp_ret) *out_dsp_ret = 0;
        return 0;
    }

    if (n_in >= 1u && n_out >= 1u && arg_ptrs[0] && arg_ptrs[n_in]) {
        const size_t len = static_cast<size_t>(
            (in->args[0].length < in->args[n_in].length) ? in->args[0].length : in->args[n_in].length);
        const auto *src = static_cast<const uint8_t *>(arg_ptrs[0]);
        auto *dst       = static_cast<uint8_t *>(arg_ptrs[n_in]);
        for (size_t i = 0u; i < len; ++i) {
            dst[i] = static_cast<uint8_t>(src[i] ^ 0xA5u);
        }
    }
    if (out_dsp_ret) *out_dsp_ret = 0;
    return 0;
}

int live_like_cdsp_invoke_cb(void *cb_ctx, const MuyuCdspInvokeIn *in,
                             void *const *arg_ptrs, int32_t *out_dsp_ret)
{
    auto *mode = static_cast<std::atomic<uint32_t> *>(cb_ctx);
    const uint32_t cur_mode = mode ? mode->load(std::memory_order_relaxed) : 0u;
    const uint32_t method = MUYU_RPC_SC_METHOD(in->sc);
    const uint32_t n_in   = MUYU_RPC_SC_INBUFS(in->sc);
    const uint32_t n_out  = MUYU_RPC_SC_OUTBUFS(in->sc);

    /* HANDLE_UTILITIES (2) method 0: fastrpc_get_info_from_dsp */
    if (in->handle == MUYU_RPC_HANDLE_UTILITIES && method == 0u && n_in == 1u && n_out == 1u) {
        uint32_t req_cnt = 0u;
        std::memcpy(&req_cnt, arg_ptrs[0], sizeof(req_cnt));
        /* mode 1: simulate firmware accepting only <= 31 attrs (tests fallback retry!) */
        if (cur_mode == 1u && req_cnt > MUYU_CDSP_DSP_ATTR_FALLBACK_COUNT) {
            if (out_dsp_ret) *out_dsp_ret = 14; /* AEE_EBADPARM */
            return 0;
        }
        auto *dst = static_cast<uint32_t *>(arg_ptrs[1]);
        std::memset(dst, 0, static_cast<size_t>(req_cnt) * sizeof(uint32_t));
        dst[MUYU_CDSP_ATTR_UNSIGNED_PD_SUPPORT - 1u] = 1u;
        dst[MUYU_CDSP_ATTR_HVX_SUPPORT_64B - 1u]     = 4u;
        dst[MUYU_CDSP_ATTR_HVX_SUPPORT_128B - 1u]    = 4u;
        dst[MUYU_CDSP_ATTR_VTCM_PAGE - 1u]           = 2u * 1024u * 1024u;
        dst[MUYU_CDSP_ATTR_VTCM_COUNT - 1u]          = 4u;
        dst[MUYU_CDSP_ATTR_ARCH_VER - 1u]            = 0x75u;
        dst[MUYU_CDSP_ATTR_HMX_SUPPORT_DEPTH - 1u]   = 1u;
        dst[MUYU_CDSP_ATTR_HMX_SUPPORT_SPATIAL - 1u] = 1u;
        if (out_dsp_ret) *out_dsp_ret = 0;
        return 0;
    }

    /* mode 2: simulate live fastrpc_shell_unsigned_3 without GEMM skel (HANDLE_UTILITIES m=1 fails) */
    if (cur_mode == 2u && in->handle == MUYU_RPC_HANDLE_UTILITIES && method == 1u) {
        if (out_dsp_ret) *out_dsp_ret = 20; /* AEE_EUNSUPPORTED */
        return 0;
    }

    if (out_dsp_ret) *out_dsp_ret = 0;
    return 0;
}

void test_dsp_info_ping_and_error_handling()
{
    std::atomic<uint32_t> cb_mode{0u};
    muyu_cdsp_mock_config_t mcfg{};
    mcfg.boot_state      = MuyuCdspBootReady;
    mcfg.status_flags    = MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED |
                           MUYU_CDSP_STATUS_FLAG_VPU_GATE_PASSED |
                           MUYU_CDSP_STATUS_FLAG_GLINK_UP |
                           MUYU_CDSP_STATUS_FLAG_DMA_COHERENT |
                           MUYU_CDSP_STATUS_FLAG_MXC_PRESERVED |
                           MUYU_CDSP_STATUS_FLAG_HMX_PRESENT |
                           MUYU_CDSP_STATUS_FLAG_UNSIGNED_PD;
    mcfg.max_contexts    = 4u;
    mcfg.max_buffers     = 32u;
    mcfg.vtcm_size_bytes = 8ULL * 1024ULL * 1024ULL;
    mcfg.invoke_cb       = live_like_cdsp_invoke_cb;
    mcfg.invoke_cb_ctx   = &cb_mode;

    muyu_cdsp_mock_t *mock = muyu_cdsp_mock_create(&mcfg);
    CHECK(mock != nullptr);

    /* 1. get_caps surfaces unsigned_pd_supported */
    muyu_cdsp_caps_t caps{};
    CHECK(muyu_cdsp_get_caps(muyu_cdsp_mock_transport(mock), &caps) == 0);
    CHECK(caps.unsigned_pd_supported);
    CHECK(caps.hmx_present);
    CHECK(caps.status.vtcm_size_bytes == 8ULL * 1024ULL * 1024ULL);

    /* 2. Corrupt/non-ELF shell rejected fail-closed with -ENOEXEC */
    const uint8_t bad_shell[32] = { 'N', 'O', 'T', '_', 'E', 'L', 'F' };
    muyu_cdsp_session_config_t bad_ucfg{};
    bad_ucfg.pd_mode     = MuyuCdspPdUser;
    bad_ucfg.unsigned_pd = true;
    bad_ucfg.shell_bytes = bad_shell;
    bad_ucfg.shell_len   = sizeof(bad_shell);
    bad_ucfg.transport   = muyu_cdsp_mock_transport(mock);
    muyu_cdsp_session_t *bad_sess = nullptr;
    CHECK(muyu_cdsp_open(&bad_ucfg, &bad_sess) == -ENOEXEC);
    CHECK(bad_sess == nullptr);

    /* 3. InitAttach dsp_ret propagation via muyu_cdsp_open_ex */
    muyu_cdsp_session_config_t root_cfg{};
    root_cfg.pd_mode   = MuyuCdspPdRoot;
    root_cfg.transport = muyu_cdsp_mock_transport(mock);
    muyu_cdsp_mock_inject_next_open_error(mock, 0, static_cast<int32_t>(0x80000600u));
    int32_t open_dsp_ret = 0;
    muyu_cdsp_session_t *sess = nullptr;
    CHECK(muyu_cdsp_open_ex(&root_cfg, &sess, &open_dsp_ret) == -EIO);
    CHECK(sess == nullptr);
    CHECK(open_dsp_ret == static_cast<int32_t>(0x80000600u));

    /* 4. RootPD query_dsp_info decodes exact off-by-one DSP attributes */
    CHECK(muyu_cdsp_open_ex(&root_cfg, &sess, &open_dsp_ret) == 0);
    CHECK(sess != nullptr && open_dsp_ret == 0);

    muyu_cdsp_dsp_info_t info{};
    muyu_cdsp_invoke_result_t ires{};
    uint32_t rtt_us = 0u;
    CHECK(muyu_cdsp_query_dsp_info(sess, &info, &rtt_us, &ires) == 0);
    CHECK(info.valid);
    CHECK(info.domain_support == 1u);
    CHECK(info.unsigned_pd_support == 1u);
    CHECK(info.hvx_support_64b == 4u);
    CHECK(info.hvx_support_128b == 4u);
    CHECK(info.vtcm_page_bytes == 2u * 1024u * 1024u);
    CHECK(info.vtcm_count == 4u);
    CHECK(info.vtcm_size_bytes == 8ULL * 1024ULL * 1024ULL);
    CHECK(info.arch_ver == 0x75u);
    CHECK(info.hmx_support_depth == 1u);
    CHECK(info.hmx_support_spatial == 1u);
    CHECK(ires.status == 0 && ires.dsp_ret == 0);

    /* 5. Fallback retry from 259 -> 31 attrs succeeds cleanly */
    cb_mode.store(1u, std::memory_order_relaxed);
    std::memset(&info, 0, sizeof(info));
    CHECK(muyu_cdsp_query_dsp_info(sess, &info, &rtt_us, &ires) == 0);
    CHECK(info.valid && info.arch_ver == 0x75u && info.attr_count == 32u);
    cb_mode.store(0u, std::memory_order_relaxed);

    /* 6. Non-zero dsp_ret (0x80000600 or -11) MUST fail ping immediately! */
    muyu_cdsp_mock_inject_next_invoke_error(mock, 0, static_cast<int32_t>(0x80000600u));
    std::memset(&ires, 0, sizeof(ires));
    CHECK(muyu_cdsp_ping(sess, &rtt_us, &ires) == -EIO);
    CHECK(ires.status == 0 && static_cast<uint32_t>(ires.dsp_ret) == 0x80000600u);

    /* Inject non-zero dsp_ret with abi_status=-11 -> immediate -11 failure */
    muyu_cdsp_mock_inject_next_invoke_error(mock, -11, -11);
    std::memset(&ires, 0, sizeof(ires));
    CHECK(muyu_cdsp_ping(sess, &rtt_us, &ires) == -11);
    CHECK(ires.dsp_ret == -11);

    /* Direct invoke callback returning 0x80000600 on both 259 and 31 -> ping MUST fail */
    muyu_cdsp_close(sess);
    muyu_cdsp_mock_destroy(mock);

    /* Verify default mock HANDLE_UTILITIES(2) method 0 works with custom attrs */
    muyu_cdsp_mock_config_t def_cfg{};
    def_cfg.boot_state   = MuyuCdspBootReady;
    def_cfg.status_flags = MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED |
                           MUYU_CDSP_STATUS_FLAG_GLINK_UP |
                           MUYU_CDSP_STATUS_FLAG_HMX_PRESENT |
                           MUYU_CDSP_STATUS_FLAG_UNSIGNED_PD;
    def_cfg.vtcm_size_bytes = 2ULL * 1024ULL * 1024ULL;
    muyu_cdsp_mock_t *def_mock = muyu_cdsp_mock_create(&def_cfg);
    CHECK(def_mock != nullptr);

    uint32_t custom_attrs[16] = {};
    custom_attrs[MUYU_CDSP_ATTR_UNSIGNED_PD_SUPPORT] = 1u;
    custom_attrs[MUYU_CDSP_ATTR_HVX_SUPPORT_128B]    = 4u;
    custom_attrs[MUYU_CDSP_ATTR_VTCM_PAGE]           = 4u * 1024u * 1024u;
    custom_attrs[MUYU_CDSP_ATTR_VTCM_COUNT]          = 1u;
    custom_attrs[MUYU_CDSP_ATTR_ARCH_VER]            = 0x73u;
    custom_attrs[MUYU_CDSP_ATTR_HMX_SUPPORT_DEPTH]   = 1u;
    custom_attrs[MUYU_CDSP_ATTR_HMX_SUPPORT_SPATIAL] = 1u;
    muyu_cdsp_mock_set_dsp_attrs(def_mock, custom_attrs, 16u);

    root_cfg.transport = muyu_cdsp_mock_transport(def_mock);
    CHECK(muyu_cdsp_open(&root_cfg, &sess) == 0);
    std::memset(&info, 0, sizeof(info));
    CHECK(muyu_cdsp_query_dsp_info(sess, &info, &rtt_us, &ires) == 0);
    CHECK(info.valid && info.arch_ver == 0x73u && info.vtcm_size_bytes == 4ULL * 1024ULL * 1024ULL);
    muyu_cdsp_close(sess);
    muyu_cdsp_mock_destroy(def_mock);

    std::printf("[PASS] RootPD DSP capability query, fallback retry, ELF guard, and dsp_ret error suite\n");
}

void test_shell_resolution_and_remote_handle64()
{
    char shell_tmp[128];
    std::snprintf(shell_tmp, sizeof(shell_tmp), "/tmp/muyu-cdsp-shell-%d.bin", static_cast<int>(getpid()));
    {
        FILE *fp = std::fopen(shell_tmp, "wb");
        CHECK(fp != nullptr);
        const uint8_t elf_hdr[64] = { 0x7Fu, 'E', 'L', 'F', 1u, 1u, 1u, 0u };
        CHECK(std::fwrite(elf_hdr, 1u, sizeof(elf_hdr), fp) == sizeof(elf_hdr));
        std::fclose(fp);
    }

    /* 1. Shell path resolution precedence */
    char resolved[256];
    CHECK(muyu_cdsp_resolve_shell_path(shell_tmp, true, resolved, sizeof(resolved)) == 0);
    CHECK(std::strcmp(resolved, shell_tmp) == 0);
    CHECK(muyu_cdsp_resolve_shell_path("/tmp/nonexistent-muyu-shell-999999", true, resolved, sizeof(resolved)) == -ENOENT);

    CHECK(setenv(MUYU_CDSP_SHELL_PATH_ENV, shell_tmp, 1) == 0);
    CHECK(muyu_cdsp_resolve_shell_path(nullptr, true, resolved, sizeof(resolved)) == 0);
    CHECK(std::strcmp(resolved, shell_tmp) == 0);

    /* 2. Runtime backend switch + remote_handle64_open/invoke/close on CDSP_DOMAIN_ID */
    std::atomic<uint64_t> rpc_calls{0u};
    muyu_cdsp_mock_config_t mcfg{};
    mcfg.boot_state      = MuyuCdspBootReady;
    mcfg.status_flags    = MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED |
                           MUYU_CDSP_STATUS_FLAG_VPU_GATE_PASSED |
                           MUYU_CDSP_STATUS_FLAG_GLINK_UP |
                           MUYU_CDSP_STATUS_FLAG_DMA_COHERENT |
                           MUYU_CDSP_STATUS_FLAG_MXC_PRESERVED |
                           MUYU_CDSP_STATUS_FLAG_HMX_PRESENT;
    mcfg.max_contexts    = 4u;
    mcfg.max_buffers     = 32u;
    mcfg.vtcm_size_bytes = 2ULL * 1024ULL * 1024ULL;
    mcfg.invoke_cb       = remotectl_mock_invoke_cb;
    mcfg.invoke_cb_ctx   = &rpc_calls;

    muyu_cdsp_mock_t *mock = muyu_cdsp_mock_create(&mcfg);
    CHECK(mock != nullptr);

    muyu_cdsp_set_default_transport(muyu_cdsp_mock_transport(mock));
    CHECK(muyu_cdsp_get_default_transport() == muyu_cdsp_mock_transport(mock));

    /* remote_session_control unsigned PD request for CDSP_DOMAIN_ID */
    muyu_rpc_unsigned_module_req_t ureq{};
    ureq.domain = static_cast<int32_t>(CDSP_DOMAIN_ID);
    ureq.enable = 1;
    CHECK(remote_session_control(DSPRPC_CONTROL_UNSIGNED_MODULE, &ureq, sizeof(ureq)) == 0);

    /* Non-CDSP domain rejected */
    muyu_rpc_unsigned_module_req_t bad_dom{};
    bad_dom.domain = static_cast<int32_t>(ADSP_DOMAIN_ID);
    bad_dom.enable = 1;
    CHECK(remote_session_control(DSPRPC_CONTROL_UNSIGNED_MODULE, &bad_dom, sizeof(bad_dom)) == -ENODEV);

    remote_handle64 h_bad = 0u;
    CHECK(remote_handle64_open("file:///libfoo.so?_dom=adsp", &h_bad) == -ENODEV);

    /* Open unsigned Compute PD handle via CDSP_DOMAIN_ID + MUYU_CDSP_SHELL_PATH */
    remote_handle64 h1 = 0u;
    remote_handle64 h2 = 0u;
    remote_handle64 h_miss = 0u;
    CHECK(remote_handle64_open("file:///missing_skel.so?_dom=cdsp", &h_miss) == -5);
    CHECK(h_miss == 0u);
    CHECK(remote_handle64_open("file:///libmuyu_skel.so?_dom=cdsp", &h1) == 0);
    CHECK(h1 != 0u);
    CHECK(remote_handle64_open("file:///libmuyu_skel2.so?_dom=cdsp", &h2) == 0);
    CHECK(h2 != 0u && h2 != h1);
    /* Shared CDSP UserPD opened cleanly */
    CHECK(muyu_cdsp_mock_total_opens(mock) == 2u); /* 1st closed on missing_skel failure, 2nd shared by h1+h2 */

    /* Invoke over remote_handle64 */
    uint8_t in_buf[16];
    uint8_t out_buf[16];
    for (size_t i = 0u; i < sizeof(in_buf); ++i) in_buf[i] = static_cast<uint8_t>(i + 7u);
    std::memset(out_buf, 0, sizeof(out_buf));

    remote_arg_t rargs[2]{};
    rargs[0].buf.pv = in_buf;
    rargs[0].buf.n  = sizeof(in_buf);
    rargs[1].buf.pv = out_buf;
    rargs[1].buf.n  = sizeof(out_buf);
    CHECK(remote_handle64_invoke(h1, MUYU_RPC_SCALARS_MAKE(3u, 1u, 1u), rargs) == 0);
    for (size_t i = 0u; i < sizeof(in_buf); ++i) {
        CHECK(out_buf[i] == static_cast<uint8_t>(in_buf[i] ^ 0xA5u));
    }

    /* Close both handles and verify shared CDSP session cleans up cleanly */
    CHECK(remote_handle64_close(h1) == 0);
    CHECK(remote_handle64_close(h1) == -ENOENT);
    MuyuCdspStatus mst{};
    muyu_cdsp_mock_get_status(mock, &mst);
    CHECK(mst.active_contexts == 1u);

    CHECK(remote_handle64_close(h2) == 0);
    muyu_cdsp_mock_get_status(mock, &mst);
    CHECK(mst.active_contexts == 0u);

    /* Restore default transport and remove temp shell */
    muyu_cdsp_set_default_transport(nullptr);
    CHECK(muyu_cdsp_get_default_transport() == muyu_cdsp_transport_iokit());
    unsetenv(MUYU_CDSP_SHELL_PATH_ENV);
    (void)unlink(shell_tmp);
    muyu_cdsp_mock_destroy(mock);

    std::printf("[PASS] shell resolution + remote_handle64 CDSP_DOMAIN_ID suite (calls=%llu)\n",
                static_cast<unsigned long long>(rpc_calls.load()));
}

void test_muyu_npu_probe_cli_and_bench()
{
    char tsv_path[128];
    char out_path[128];
    std::snprintf(tsv_path, sizeof(tsv_path), "/tmp/muyu-probe-ane-%d.tsv", static_cast<int>(getpid()));
    std::snprintf(out_path, sizeof(out_path), "/tmp/muyu-probe-out-%d.txt", static_cast<int>(getpid()));
    (void)unlink(tsv_path);

    {
        FILE *fp = std::fopen(tsv_path, "w");
        CHECK(fp != nullptr);
        std::fprintf(fp, "# hash\tstate\tpass_cnt\tmin_cos\tmax_abs\tmax_rel\truntime_fp\tnote\n");
        std::fprintf(fp, "m1\tPROMOTED_NPU\t3\t0.9999\t0.001\t0.002\tmuyu-ane-v1\tok\n");
        std::fprintf(fp, "m2\tPROBING\t1\t0.9995\t0.003\t0.004\tmuyu-ane-v1\tok\n");
        std::fprintf(fp, "m3\tDEMOTED_CPU\t0\t0.5000\t1.200\t0.800\tmuyu-ane-v1\tmismatch\n");
        std::fclose(fp);
    }

    /* 1. ANE gate TSV summary parsing */
    muyu_probe_ane_summary_t ane{};
    CHECK(muyu_npu_probe_read_ane_gate(tsv_path, "/tmp/nonexistent-muyu-npud.sock", &ane) == 0);
    CHECK(ane.tsv_exists);
    CHECK(!ane.npud_sock_exists);
    CHECK(ane.total_entries == 3u);
    CHECK(ane.promoted_npu == 1u);
    CHECK(ane.probing == 1u);
    CHECK(ane.demoted_cpu == 1u);
    CHECK(std::strcmp(ane.last_runtime_fp, "muyu-ane-v1") == 0);

    /* 2. Disabled (muyu-cdsp=0) graceful reporting */
    muyu_cdsp_mock_config_t mcfg{};
    mcfg.boot_state   = MuyuCdspBootOff;
    mcfg.status_flags = 0u;
    mcfg.max_contexts = 11u;
    muyu_cdsp_mock_t *mock = muyu_cdsp_mock_create(&mcfg);
    CHECK(mock != nullptr);

    muyu_probe_ioreg_info_t fake_ioreg{};
    fake_ioreg.found           = true;
    std::snprintf(fake_ioreg.service_name, sizeof(fake_ioreg.service_name), "MuyuCdsp");
    fake_ioreg.has_state       = true;
    std::snprintf(fake_ioreg.state, sizeof(fake_ioreg.state), "disabled");
    fake_ioreg.has_enabled     = true;
    fake_ioreg.enabled         = 0;
    fake_ioreg.has_pas_rc      = true;
    fake_ioreg.pas_rc          = 0;
    fake_ioreg.has_glink_open  = true;
    fake_ioreg.glink_open      = 0;
    fake_ioreg.has_hmx_present = true;
    fake_ioreg.hmx_present     = 1;
    fake_ioreg.has_cb_count    = true;
    fake_ioreg.cb_count        = 11;
    fake_ioreg.has_invokes     = true;
    fake_ioreg.invokes         = 0;

    muyu_probe_options_t opts{};
    opts.do_ioreg       = true;
    opts.do_caps        = true;
    opts.do_ane         = true;
    opts.ane_tsv_path   = tsv_path;
    opts.transport      = muyu_cdsp_mock_transport(mock);
    opts.ioreg_override = &fake_ioreg;

    FILE *out_fp = std::fopen(out_path, "w");
    CHECK(out_fp != nullptr);
    /* Default report succeeds even when disabled */
    CHECK(muyu_npu_probe_run(&opts, out_fp) == MUYU_PROBE_EXIT_OK);

    /* --ping and --bench gracefully return MUYU_PROBE_EXIT_NOT_READY (2) when disabled */
    opts.do_ping  = true;
    opts.do_bench = true;
    CHECK(muyu_npu_probe_run(&opts, out_fp) == MUYU_PROBE_EXIT_NOT_READY);

    /* Faulted state returns MUYU_PROBE_EXIT_FAULTED (3) */
    muyu_cdsp_mock_set_boot_state(mock, MuyuCdspBootFaulted, -110);
    CHECK(muyu_npu_probe_run(&opts, out_fp) == MUYU_PROBE_EXIT_FAULTED);

    /* 3. Ready state without shell: --ping passes (RootPD), --bench reports SHELL_MISSING (4) */
    muyu_cdsp_mock_set_boot_state(mock, MuyuCdspBootReady, 0);
    muyu_cdsp_mock_set_status_flags(
        mock,
        MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED |
        MUYU_CDSP_STATUS_FLAG_VPU_GATE_PASSED |
        MUYU_CDSP_STATUS_FLAG_GLINK_UP |
        MUYU_CDSP_STATUS_FLAG_DMA_COHERENT |
        MUYU_CDSP_STATUS_FLAG_MXC_PRESERVED);
    muyu_cdsp_mock_set_vtcm_size(mock, 2ULL * 1024ULL * 1024ULL);

    opts.do_ping  = true;
    opts.do_bench = false;
    opts.use_user_pd_for_ping = false;
    CHECK(muyu_npu_probe_run(&opts, out_fp) == MUYU_PROBE_EXIT_OK);

    /* --user-pd --ping without shell returns SHELL_MISSING (4) */
    opts.use_user_pd_for_ping = true;
    CHECK(muyu_npu_probe_run(&opts, out_fp) == MUYU_PROBE_EXIT_SHELL_MISSING);
    opts.use_user_pd_for_ping = false;

    /* Non-zero dsp_ret (-11 AND 0x80000600 with abi_status=0) on --ping MUST return MUYU_PROBE_EXIT_ERROR (1) */
    muyu_cdsp_mock_inject_next_invoke_error(mock, -11, -11);
    CHECK(muyu_npu_probe_run(&opts, out_fp) == MUYU_PROBE_EXIT_ERROR);
    muyu_cdsp_mock_inject_next_invoke_error(mock, 0, static_cast<int32_t>(0x80000600u));
    CHECK(muyu_npu_probe_run(&opts, out_fp) == MUYU_PROBE_EXIT_ERROR);

    opts.do_ping  = false;
    opts.do_bench = true;
    opts.bench_iters = 4u;
    opts.bench_dim   = 32u;
    CHECK(muyu_npu_probe_run(&opts, out_fp) == MUYU_PROBE_EXIT_SHELL_MISSING);

    /* 4. Ready state WITH shell: --user-pd --ping, FP16/INT8 HVX/HMX GEMM, and --skel succeed */
    const uint8_t fake_shell[64] = { 0x7Fu, 'E', 'L', 'F', 1u, 2u, 3u, 4u };
    opts.shell_bytes = fake_shell;
    opts.shell_len   = sizeof(fake_shell);
    opts.do_ping     = true;
    opts.do_bench    = false;
    opts.use_user_pd_for_ping = true;
    CHECK(muyu_npu_probe_run(&opts, out_fp) == MUYU_PROBE_EXIT_OK);

    opts.do_ping     = false;
    opts.do_bench    = true;
    opts.use_user_pd_for_ping = false;
    opts.bench_dtype = MUYU_PROBE_BENCH_FP16;
    opts.require_hmx = false;
    CHECK(muyu_npu_probe_run(&opts, out_fp) == MUYU_PROBE_EXIT_OK);

    opts.bench_dtype = MUYU_PROBE_BENCH_INT8;
    CHECK(muyu_npu_probe_run(&opts, out_fp) == MUYU_PROBE_EXIT_OK);

    /* --hmx fails closed when HMX flag is absent, passes once HMX flag is present */
    opts.require_hmx = true;
    CHECK(muyu_npu_probe_run(&opts, out_fp) == MUYU_PROBE_EXIT_NOT_READY);

    muyu_cdsp_mock_set_status_flags(
        mock,
        MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED |
        MUYU_CDSP_STATUS_FLAG_VPU_GATE_PASSED |
        MUYU_CDSP_STATUS_FLAG_GLINK_UP |
        MUYU_CDSP_STATUS_FLAG_DMA_COHERENT |
        MUYU_CDSP_STATUS_FLAG_MXC_PRESERVED |
        MUYU_CDSP_STATUS_FLAG_HMX_PRESENT |
        MUYU_CDSP_STATUS_FLAG_UNSIGNED_PD);
    CHECK(muyu_npu_probe_run(&opts, out_fp) == MUYU_PROBE_EXIT_OK);

    /* Explicit --skel URI opens via remotectl_open SC(0,2,2) and closes via SC(1,1,2) */
    opts.skel_uri = "file:///libmuyu_skel.so?_dom=cdsp";
    CHECK(muyu_npu_probe_run(&opts, out_fp) == MUYU_PROBE_EXIT_OK);
    opts.skel_uri = nullptr;

    /* Verify no leaked contexts/buffers/perf votes after bench */
    MuyuCdspStatus mst{};
    muyu_cdsp_mock_get_status(mock, &mst);
    CHECK(mst.active_contexts == 0u);
    CHECK(mst.active_buffers == 0u);
    CHECK(muyu_cdsp_mock_perf_vote_active(mock) == 0u);

    /* 5. Live-like UserPD without GEMM skel falls back cleanly to timed userpd-rpc-smoke */
    std::atomic<uint32_t> smoke_mode{2u};
    muyu_cdsp_mock_config_t scfg_m{};
    scfg_m.boot_state      = MuyuCdspBootReady;
    scfg_m.status_flags    = MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED |
                             MUYU_CDSP_STATUS_FLAG_VPU_GATE_PASSED |
                             MUYU_CDSP_STATUS_FLAG_GLINK_UP |
                             MUYU_CDSP_STATUS_FLAG_DMA_COHERENT |
                             MUYU_CDSP_STATUS_FLAG_MXC_PRESERVED |
                             MUYU_CDSP_STATUS_FLAG_HMX_PRESENT |
                             MUYU_CDSP_STATUS_FLAG_UNSIGNED_PD;
    scfg_m.max_contexts    = 4u;
    scfg_m.max_buffers     = 32u;
    scfg_m.vtcm_size_bytes = 8ULL * 1024ULL * 1024ULL;
    scfg_m.invoke_cb       = live_like_cdsp_invoke_cb;
    scfg_m.invoke_cb_ctx   = &smoke_mode;
    muyu_cdsp_mock_t *smoke_mock = muyu_cdsp_mock_create(&scfg_m);
    CHECK(smoke_mock != nullptr);

    opts.transport = muyu_cdsp_mock_transport(smoke_mock);
    opts.do_ping   = true;
    opts.do_bench  = true;
    CHECK(muyu_npu_probe_run(&opts, out_fp) == MUYU_PROBE_EXIT_OK);
    muyu_cdsp_mock_get_status(smoke_mock, &mst);
    CHECK(mst.active_contexts == 0u);
    CHECK(mst.active_buffers == 0u);
    CHECK(muyu_cdsp_mock_perf_vote_active(smoke_mock) == 0u);
    muyu_cdsp_mock_destroy(smoke_mock);

    std::fclose(out_fp);
    (void)unlink(out_path);
    (void)unlink(tsv_path);
    muyu_cdsp_mock_destroy(mock);

    std::printf("[PASS] muyu-npu-probe IORegistry/caps/ping/bench/ANE-gate suite\n");
}

} // namespace

int main()
{
    test_libcdsprpc_init_mmap_invoke_fault();
    test_muyu_npud_64_client_stress();
    test_muyu_npud_perf_vote_concurrency_and_rollback();
    test_gate_rounding_and_reference_errors();
    test_muyu_ane_gate_dualcheck_and_persistence();
    test_muyu_npu_graph_validation_fail_closed();
    test_dsp_info_ping_and_error_handling();
    test_shell_resolution_and_remote_handle64();
    test_muyu_npu_probe_cli_and_bench();
    std::printf("ALL cdsp_npu_host TESTS PASSED\n");
    return 0;
}
