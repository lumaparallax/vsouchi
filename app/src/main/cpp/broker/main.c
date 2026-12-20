/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Master control-plane mailroom, per-provider stream routers, and multi-node accept loop.
#include <jni.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/uio.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <signal.h>
#include <errno.h>
#include <time.h>
#include <poll.h>
#include "broker/internal.h"

ClientContext *g_clients_head = NULL;
int g_active_clients = 0;
pthread_mutex_t g_clients_mutex = PTHREAD_MUTEX_INITIALIZER;

int g_master_bridge_fd = -1;
pthread_mutex_t g_master_tx_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_master_cond = PTHREAD_COND_INITIALIZER;

static int g_lock_fd = -1;
static volatile sig_atomic_t g_shutdown_requested = 0;
static volatile sig_atomic_t g_signal_wake_fd = -1;
static char g_pid_path[VSOUCHI_PATH_MAX];
static JavaVM *g_jvm = NULL;
static jclass g_daemon_entry_class = NULL;
static jmethodID g_request_wake_mid = NULL;

static ssize_t read_exact_fd(int fd, void *buf, size_t count) {
    size_t total = 0;
    char *p = (char *)buf;
    while (total < count) {
        ssize_t r = read(fd, p + total, count - total);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return 0;
        total += (size_t)r;
    }
    return (ssize_t)total;
}

static ssize_t recv_header_with_fds(int fd, void *hdr_buf, size_t hdr_size,
                                    int *out_fds, int max_fds, int *out_fd_count) {
    *out_fd_count = 0;

    struct msghdr msg = {0};
    struct iovec iov[1] = {{ hdr_buf, hdr_size }};
    msg.msg_iov = iov;
    msg.msg_iovlen = 1;

    char cmsg_buf[CMSG_SPACE(32 * sizeof(int))] = {0};
    msg.msg_control = cmsg_buf;
    msg.msg_controllen = sizeof(cmsg_buf);

    ssize_t n = 0;
    while (1) {
        n = recvmsg(fd, &msg, 0);
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    if (n <= 0) return n;

    struct cmsghdr *cmsg;
    for (cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
            int count = (int)((cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int));
            int *src_fds = (int *)CMSG_DATA(cmsg);
            int copy_count = (count > max_fds) ? max_fds : count;
            if (copy_count > 0) {
                memcpy(out_fds, src_fds, (size_t)copy_count * sizeof(int));
            }
            for (int i = copy_count; i < count; i++) {
                if (src_fds[i] >= 0) close(src_fds[i]);
            }
            *out_fd_count = copy_count;
            break;
        }
    }

    if ((size_t)n < hdr_size) {
        ssize_t rem = read_exact_fd(fd, (char *)hdr_buf + n, hdr_size - (size_t)n);
        if (rem <= 0) {
            for (int i = 0; i < *out_fd_count; i++) {
                if (out_fds[i] >= 0) close(out_fds[i]);
            }
            *out_fd_count = 0;
            return rem;
        }
    }

    return (ssize_t)hdr_size;
}

static void send_master_ctrl_reply(int master_fd, uint32_t msg_type, uint32_t req_id,
                                   int32_t status, const void *payload, uint32_t payload_size) {
    IpcCtrlHeader reply = {
        .msg_type     = msg_type,
        .flags        = CTRL_FLAG_REPLY,
        .req_id       = req_id,
        .status       = status,
        .payload_size = payload_size
    };

    struct iovec iov[2];
    iov[0].iov_base = &reply;
    iov[0].iov_len = sizeof(reply);
    int iov_cnt = 1;
    if (payload && payload_size > 0) {
        iov[1].iov_base = (void *)payload;
        iov[1].iov_len = payload_size;
        iov_cnt = 2;
    }

    pthread_mutex_lock(&g_master_tx_mutex);
    if (g_master_bridge_fd == master_fd && g_master_bridge_fd >= 0) {
        ssize_t ignored = writev(g_master_bridge_fd, iov, iov_cnt);
        (void)ignored;
    }
    pthread_mutex_unlock(&g_master_tx_mutex);
}

int broker_send_ctrl_event(uint32_t msg_type, int32_t status, const void *payload, uint32_t payload_size) {
    IpcCtrlHeader evt = {
        .msg_type     = msg_type,
        .flags        = CTRL_FLAG_EVENT,
        .req_id       = 0,
        .status       = status,
        .payload_size = payload_size
    };

    struct iovec iov[2];
    iov[0].iov_base = &evt;
    iov[0].iov_len = sizeof(evt);
    int iov_cnt = 1;
    if (payload && payload_size > 0) {
        iov[1].iov_base = (void *)payload;
        iov[1].iov_len = payload_size;
        iov_cnt = 2;
    }

    int rc = -ENODEV;
    pthread_mutex_lock(&g_master_tx_mutex);
    if (g_master_bridge_fd >= 0) {
        if (writev(g_master_bridge_fd, iov, iov_cnt) > 0) {
            rc = 0;
        } else {
            rc = -EIO;
        }
    }
    pthread_mutex_unlock(&g_master_tx_mutex);
    return rc;
}

void broker_trigger_wake(void) {
    if (!g_jvm || !g_daemon_entry_class || !g_request_wake_mid) return;
    JNIEnv *env = NULL;
    int attached = 0;
    jint res = (*g_jvm)->GetEnv(g_jvm, (void**)&env, JNI_VERSION_1_6);
    if (res == JNI_EDETACHED) {
        if ((*g_jvm)->AttachCurrentThread(g_jvm, &env, NULL) == 0) {
            attached = 1;
        }
    }
    if (env) {
        (*env)->CallStaticVoidMethod(env, g_daemon_entry_class, g_request_wake_mid);
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
        }
    }
    if (attached) {
        (*g_jvm)->DetachCurrentThread(g_jvm);
    }
}

int broker_ensure_bridge(VirtualNodeEntry *node) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 4; // 4-second shared deadline for service wake and provider registration

    pthread_mutex_lock(&g_master_tx_mutex);
    if (g_master_bridge_fd < 0) {
        printf("[Broker] Master bridge connection offline. Requesting on-demand APK wake...\n");
        broker_trigger_wake();

        while (g_master_bridge_fd == -1) {
            int rc = pthread_cond_timedwait(&g_master_cond, &g_master_tx_mutex, &ts);
            if (rc != 0 && g_master_bridge_fd == -1) {
                printf("[Broker] APK wake timeout after 4s.\n");
                pthread_mutex_unlock(&g_master_tx_mutex);
                return -1;
            }
        }
    }
    pthread_mutex_unlock(&g_master_tx_mutex);

    if (node) {
        if (broker_registry_wait_for_node_provider(node, &ts) < 0) {
            printf("[Broker] Provider for node (%u:%d) did not register within timeout.\n",
                   node->subsystem_id, node->node_index);
            return -1;
        }
    }
    return 0;
}

static void* provider_router_thread_func(void* arg) {
    ProviderContext *provider = (ProviderContext *)arg;
    int stream_fd = provider->stream_fd;
    uint32_t provider_id = provider->provider_id;
    uint32_t subsystem_id = provider->subsystem_id;

    while (1) {
        IpcInboundHeader hdr;
        int fds[32];
        int fd_count = 0;

        if (recv_header_with_fds(stream_fd, &hdr, sizeof(hdr), fds, 32, &fd_count) <= 0) {
            break;
        }

        if (hdr.payload_size > MAX_PAYLOAD) {
            for (int i = 0; i < fd_count; i++) {
                if (fds[i] >= 0) close(fds[i]);
            }
            break;
        }

        char temp_payload[MAX_PAYLOAD];
        if (hdr.payload_size > 0) {
            if (read_exact_fd(stream_fd, temp_payload, hdr.payload_size) <= 0) {
                for (int i = 0; i < fd_count; i++) {
                    if (fds[i] >= 0) close(fds[i]);
                }
                break;
            }
        }

        pthread_mutex_lock(&g_clients_mutex);
        ClientContext *ctx = NULL;
        for (ClientContext *cur = g_clients_head; cur != NULL; cur = cur->next) {
            pthread_mutex_lock(&cur->lock);
            if (cur->client_fd == (int)hdr.client_fd && cur->provider == provider) {
                ctx = cur;
                break;
            }
            pthread_mutex_unlock(&cur->lock);
        }

        if (ctx) {
            if (ctx->waiting_reply) {
                ctx->resp_status = hdr.ipc_status;
                ctx->resp_size = hdr.payload_size;
                if (hdr.payload_size > 0) {
                    memcpy(ctx->resp_payload, temp_payload, hdr.payload_size);
                }
                if (fd_count > 0) {
                    for (int i = ctx->fd_send_index; i < ctx->fd_count; i++) {
                        if (ctx->received_fds[i] >= 0) {
                            close(ctx->received_fds[i]);
                            ctx->received_fds[i] = -1;
                        }
                    }
                    memcpy(ctx->received_fds, fds, (size_t)fd_count * sizeof(int));
                    ctx->fd_count = fd_count;
                    ctx->fd_send_index = 0;
                }
                ctx->response_ready = 1;
                pthread_cond_signal(&ctx->cond);
            } else {
                for (int i = 0; i < fd_count; i++) {
                    if (fds[i] >= 0) close(fds[i]);
                }
            }
            pthread_mutex_unlock(&ctx->lock);
        } else {
            for (int i = 0; i < fd_count; i++) {
                if (fds[i] >= 0) close(fds[i]);
            }
        }
        pthread_mutex_unlock(&g_clients_mutex);
    }

    if (broker_registry_on_provider_disconnect(provider)) {
        printf("[Broker] Provider %u (subsystem %u) stream lost. Preserving nodes for grace reconnect.\n",
               provider_id, subsystem_id);
        IpcProviderDesc reset_desc;
        memset(&reset_desc, 0, sizeof(reset_desc));
        reset_desc.subsystem_id = subsystem_id;
        reset_desc.provider_id = provider_id;
        snprintf(reset_desc.name, sizeof(reset_desc.name), "%s", provider->name);

        broker_send_ctrl_event(CTRL_RESET_PROVIDER, -EIO, &reset_desc, sizeof(reset_desc));
    }

    broker_registry_release_provider(provider);
    return NULL;
}

static void* master_ctrl_thread_func(void* arg) {
    int master_fd = (int)(intptr_t)arg;

    while (1) {
        IpcCtrlHeader hdr;
        int fds[8];
        int fd_count = 0;

        if (recv_header_with_fds(master_fd, &hdr, sizeof(hdr), fds, 8, &fd_count) <= 0) {
            goto master_died;
        }

        if (hdr.payload_size > MAX_PAYLOAD) {
            for (int i = 0; i < fd_count; i++) {
                if (fds[i] >= 0) close(fds[i]);
            }
            goto master_died;
        }

        char ctrl_payload[MAX_PAYLOAD];
        if (hdr.payload_size > 0) {
            if (read_exact_fd(master_fd, ctrl_payload, hdr.payload_size) <= 0) {
                for (int i = 0; i < fd_count; i++) {
                    if (fds[i] >= 0) close(fds[i]);
                }
                goto master_died;
            }
        }

        if (hdr.msg_type == CTRL_REGISTER_PROVIDER) {
            int stream_fd = (fd_count >= 1) ? fds[0] : -1;
            for (int i = 1; i < fd_count; i++) {
                if (fds[i] >= 0) close(fds[i]);
            }

            if (hdr.payload_size < sizeof(IpcProviderDesc) || stream_fd < 0) {
                if (stream_fd >= 0) close(stream_fd);
                if (hdr.flags & CTRL_FLAG_REQUEST) {
                    send_master_ctrl_reply(master_fd, hdr.msg_type, hdr.req_id, -EINVAL, NULL, 0);
                }
                continue;
            }

            IpcProviderDesc desc;
            memcpy(&desc, ctrl_payload, sizeof(desc));
            desc.name[sizeof(desc.name) - 1] = '\0';

            ProviderContext *provider = broker_registry_register_provider(
                desc.subsystem_id, desc.provider_id, desc.name, stream_fd);
            if (!provider) {
                close(stream_fd);
                if (hdr.flags & CTRL_FLAG_REQUEST) {
                    send_master_ctrl_reply(master_fd, hdr.msg_type, hdr.req_id, -ENOSPC, NULL, 0);
                }
                continue;
            }

            pthread_t prov_tid;
            if (pthread_create(&prov_tid, NULL, provider_router_thread_func, provider) != 0) {
                broker_registry_unregister_provider(desc.provider_id);
                broker_registry_release_provider(provider);
                if (hdr.flags & CTRL_FLAG_REQUEST) {
                    send_master_ctrl_reply(master_fd, hdr.msg_type, hdr.req_id, -ENOMEM, NULL, 0);
                }
                continue;
            }
            pthread_detach(prov_tid);

            printf("[Broker] Registered provider %u ('%s') for subsystem %u.\n",
                   desc.provider_id, desc.name, desc.subsystem_id);
            if (hdr.flags & CTRL_FLAG_REQUEST) {
                send_master_ctrl_reply(master_fd, hdr.msg_type, hdr.req_id, 0, &desc, sizeof(desc));
            }
        } else if (hdr.msg_type == CTRL_UNREGISTER_PROVIDER) {
            for (int i = 0; i < fd_count; i++) {
                if (fds[i] >= 0) close(fds[i]);
            }

            if (hdr.payload_size < sizeof(IpcProviderDesc)) {
                if (hdr.flags & CTRL_FLAG_REQUEST) {
                    send_master_ctrl_reply(master_fd, hdr.msg_type, hdr.req_id, -EINVAL, NULL, 0);
                }
                continue;
            }

            IpcProviderDesc desc;
            memcpy(&desc, ctrl_payload, sizeof(desc));
            broker_registry_unregister_provider(desc.provider_id);

            if (hdr.flags & CTRL_FLAG_REQUEST) {
                send_master_ctrl_reply(master_fd, hdr.msg_type, hdr.req_id, 0, NULL, 0);
            }
        } else if (hdr.msg_type == CTRL_REGISTER_NODE) {
            for (int i = 0; i < fd_count; i++) {
                if (fds[i] >= 0) close(fds[i]);
            }

            if (hdr.payload_size < sizeof(IpcNodeDesc)) {
                if (hdr.flags & CTRL_FLAG_REQUEST) {
                    send_master_ctrl_reply(master_fd, hdr.msg_type, hdr.req_id, -EINVAL, NULL, 0);
                }
                continue;
            }

            IpcNodeDesc desc;
            memcpy(&desc, ctrl_payload, sizeof(desc));
            desc.name[sizeof(desc.name) - 1] = '\0';
            desc.bus_info[sizeof(desc.bus_info) - 1] = '\0';

            if (hdr.payload_size < sizeof(IpcNodeDesc) + desc.meta_size) {
                if (hdr.flags & CTRL_FLAG_REQUEST) {
                    send_master_ctrl_reply(master_fd, hdr.msg_type, hdr.req_id, -EINVAL, NULL, 0);
                }
                continue;
            }

            const void *meta = (desc.meta_size > 0) ? (ctrl_payload + sizeof(IpcNodeDesc)) : NULL;
            int assigned_idx = -1;
            int rc = broker_registry_register_node(&desc, meta, desc.meta_size, &assigned_idx);

            IpcNodeDesc reply_desc = desc;
            reply_desc.assigned_node_index = assigned_idx;
            reply_desc.meta_size = 0;

            if (rc == 0) {
                printf("[Broker] Materialized node %d ('%s') for subsystem %u (provider %u).\n",
                       assigned_idx, desc.name, desc.subsystem_id, desc.provider_id);
            }
            if (hdr.flags & CTRL_FLAG_REQUEST) {
                send_master_ctrl_reply(master_fd, hdr.msg_type, hdr.req_id, rc,
                                       &reply_desc, sizeof(reply_desc));
            }
        } else if (hdr.msg_type == CTRL_UNREGISTER_NODE) {
            for (int i = 0; i < fd_count; i++) {
                if (fds[i] >= 0) close(fds[i]);
            }

            if (hdr.payload_size < sizeof(IpcNodeDesc)) {
                if (hdr.flags & CTRL_FLAG_REQUEST) {
                    send_master_ctrl_reply(master_fd, hdr.msg_type, hdr.req_id, -EINVAL, NULL, 0);
                }
                continue;
            }

            IpcNodeDesc desc;
            memcpy(&desc, ctrl_payload, sizeof(desc));
            int rc = broker_registry_unregister_node(desc.subsystem_id, desc.assigned_node_index);

            if (hdr.flags & CTRL_FLAG_REQUEST) {
                send_master_ctrl_reply(master_fd, hdr.msg_type, hdr.req_id, rc, NULL, 0);
            }
        } else if (hdr.msg_type == CTRL_PRUNE_NODES) {
            for (int i = 0; i < fd_count; i++) {
                if (fds[i] >= 0) close(fds[i]);
            }

            if (hdr.payload_size < sizeof(IpcPruneNodesDesc)) {
                if (hdr.flags & CTRL_FLAG_REQUEST) {
                    send_master_ctrl_reply(master_fd, hdr.msg_type, hdr.req_id, -EINVAL, NULL, 0);
                }
                continue;
            }

            IpcPruneNodesDesc desc;
            memcpy(&desc, ctrl_payload, sizeof(desc));
            int pruned = broker_registry_prune_stale_nodes(desc.subsystem_id, desc.provider_id);
            if (pruned > 0) {
                printf("[Broker] Pruned %d stale node(s) for subsystem %u (provider %u).\n",
                       pruned, desc.subsystem_id, desc.provider_id);
            }

            if (hdr.flags & CTRL_FLAG_REQUEST) {
                send_master_ctrl_reply(master_fd, hdr.msg_type, hdr.req_id, 0, NULL, 0);
            }
        } else {
            for (int i = 0; i < fd_count; i++) {
                if (fds[i] >= 0) close(fds[i]);
            }
            if (hdr.flags & CTRL_FLAG_REQUEST) {
                send_master_ctrl_reply(master_fd, hdr.msg_type, hdr.req_id, -ENOSYS, NULL, 0);
            }
        }
    }

master_died:
    printf("[Broker] Master bridge connection lost!\n");

    pthread_mutex_lock(&g_master_tx_mutex);
    /* Bail out if nativeGetUds() already reconnected and superseded this instance */
    if (g_master_bridge_fd != master_fd) {
        pthread_mutex_unlock(&g_master_tx_mutex);
        return NULL;
    }
    close(g_master_bridge_fd);
    g_master_bridge_fd = -1;
    pthread_mutex_unlock(&g_master_tx_mutex);

    broker_registry_on_master_disconnect();
    return NULL;
}

static void daemon_signal_handler(int sig) {
    (void)sig;
    int saved_errno = errno;
    g_shutdown_requested = 1;
    int wake_fd = (int)g_signal_wake_fd;
    if (wake_fd >= 0) {
        uint64_t one = 1;
        ssize_t ignored = write(wake_fd, &one, sizeof(one));
        (void)ignored;
    }
    errno = saved_errno;
}

JNIEXPORT jint JNICALL Java_io_github_lumaparallax_vsouchi_DaemonEntry_nativeGetUds(JNIEnv *env, jclass clazz) {
    (void)env;
    (void)clazz;

    pthread_mutex_lock(&g_master_tx_mutex);
    if (g_master_bridge_fd >= 0) {
        close(g_master_bridge_fd);
        g_master_bridge_fd = -1;
    }

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
        pthread_mutex_unlock(&g_master_tx_mutex);
        return -1;
    }
    g_master_bridge_fd = sv[0];

    pthread_t master_tid;
    if (pthread_create(&master_tid, NULL, master_ctrl_thread_func, (void*)(intptr_t)sv[0]) != 0) {
        close(sv[0]);
        close(sv[1]);
        g_master_bridge_fd = -1;
        pthread_mutex_unlock(&g_master_tx_mutex);
        return -1;
    }
    pthread_detach(master_tid);

    pthread_cond_broadcast(&g_master_cond);
    pthread_mutex_unlock(&g_master_tx_mutex);

    printf("[Broker] Connected Master Control Plane to vSouchi Android App (FD %d)!\n", g_master_bridge_fd);
    return sv[1];
}

static int get_max_clients_limit(void) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
        int limit = (int)(rl.rlim_cur / 2);
        if (limit < 64) return 64;
        if (limit > 4096) return 4096;
        return limit;
    }
    return 512;
}

static void accept_on_listener(VirtualNodeEntry *node, int max_clients) {
    if (!node) return;

    while (broker_node_is_live(node) && node->listen_fd >= 0) {
        int new_fd = accept(node->listen_fd, NULL, NULL);
        if (new_fd < 0) {
            if (errno == EINTR) continue;
            break;
        }

        pthread_mutex_lock(&g_clients_mutex);
        ClientContext *ctx = NULL;
        if (g_active_clients < max_clients) {
            ctx = (ClientContext *)calloc(1, sizeof(ClientContext));
            if (ctx) {
                ctx->client_fd = new_fd;
                ctx->subsystem_id = SUBSYSTEM_ID_NONE;
                ctx->node_index = -1;
                ctx->node = NULL;
                ctx->provider = NULL;
                ctx->waiting_reply = 0;
                ctx->response_ready = 0;
                ctx->fatal_error = 0;
                ctx->fd_count = 0;
                ctx->fd_send_index = 0;

                pthread_mutex_init(&ctx->lock, NULL);
                pthread_cond_init(&ctx->cond, NULL);

                ctx->prev = NULL;
                ctx->next = g_clients_head;
                if (g_clients_head) {
                    g_clients_head->prev = ctx;
                }
                g_clients_head = ctx;
                g_active_clients++;
            }
        }
        pthread_mutex_unlock(&g_clients_mutex);

        if (ctx) {
            printf("[Broker] Shim connected (FD %d).\n", new_fd);
            fflush(stdout);
            pthread_t clerk_tid;
            if (pthread_create(&clerk_tid, NULL, clerk_thread_func, ctx) == 0) {
                pthread_detach(clerk_tid);
            } else {
                pthread_mutex_lock(&g_clients_mutex);
                if (ctx->prev) ctx->prev->next = ctx->next;
                else g_clients_head = ctx->next;
                if (ctx->next) ctx->next->prev = ctx->prev;
                g_active_clients--;
                pthread_mutex_unlock(&g_clients_mutex);

                pthread_mutex_destroy(&ctx->lock);
                pthread_cond_destroy(&ctx->cond);
                free(ctx);
                close(new_fd);
            }
        } else {
            printf("[Broker] Max clients (%d) reached. Rejecting connection.\n", max_clients);
            fflush(stdout);
            close(new_fd);
        }
    }
}

JNIEXPORT void JNICALL Java_io_github_lumaparallax_vsouchi_DaemonEntry_start(JNIEnv *env, jclass clazz) {
    (*env)->GetJavaVM(env, &g_jvm);
    g_daemon_entry_class = (jclass)(*env)->NewGlobalRef(env, clazz);
    g_request_wake_mid = (*env)->GetStaticMethodID(env, clazz, "requestWakeApp", "()V");

    const char* base_dir = vsouchi_get_vdev_path();
    mkdir(base_dir, 0777);

    char lock_path[VSOUCHI_PATH_MAX];
    snprintf(lock_path, sizeof(lock_path), "%s/vsouchi.lock", base_dir);
    g_lock_fd = open(lock_path, O_RDWR | O_CREAT, 0666);
    if (g_lock_fd < 0 || flock(g_lock_fd, LOCK_EX | LOCK_NB) < 0) {
        printf("[Broker] Failed to acquire daemon lock. Another instance may be running.\n");
        _exit(1);
    }

    snprintf(g_pid_path, sizeof(g_pid_path), "%s/vsouchi.pid", base_dir);
    FILE *pf = fopen(g_pid_path, "w");
    if (pf) {
        fprintf(pf, "%d\n", getpid());
        fclose(pf);
    }

    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    broker_registry_init(base_dir);
    g_shutdown_requested = 0;
    g_signal_wake_fd = (sig_atomic_t)broker_registry_get_wake_fd();

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = daemon_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; // Leave SA_RESTART clear so poll() returns promptly on signal
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    printf("[vSouchi] Daemon started (PID %d). Waiting passively for Bridge registration...\n", getpid());
    fflush(stdout);

    int max_clients = get_max_clients_limit();
    struct pollfd pfds[MAX_BROKER_NODES + 1];
    VirtualNodeEntry *retained_nodes[MAX_BROKER_NODES];

    while (!g_shutdown_requested) {
        int wake_fd = broker_registry_get_wake_fd();
        pfds[0].fd = wake_fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;

        int listener_count = broker_registry_collect_listeners(&pfds[1], retained_nodes, MAX_BROKER_NODES);
        int total_fds = 1 + listener_count;

        int prc = poll(pfds, (nfds_t)total_fds, -1);
        if (prc < 0) {
            for (int i = 0; i < listener_count; i++) {
                broker_registry_release_node(retained_nodes[i]);
            }
            if (errno == EINTR) {
                if (g_shutdown_requested) break;
                continue;
            }
            break;
        }

        if (pfds[0].revents & POLLIN) {
            broker_registry_drain_wake_fd();
        }

        if (g_shutdown_requested) {
            for (int i = 0; i < listener_count; i++) {
                broker_registry_release_node(retained_nodes[i]);
            }
            break;
        }

        for (int i = 0; i < listener_count; i++) {
            if (pfds[i + 1].revents & POLLIN) {
                accept_on_listener(retained_nodes[i], max_clients);
            }
            broker_registry_release_node(retained_nodes[i]);
        }
    }

    pthread_mutex_lock(&g_master_tx_mutex);
    if (g_master_bridge_fd >= 0) {
        close(g_master_bridge_fd);
        g_master_bridge_fd = -1;
    }
    pthread_mutex_unlock(&g_master_tx_mutex);

    broker_registry_teardown_all();

    if (g_pid_path[0] != '\0') {
        unlink(g_pid_path);
    }

    if (g_lock_fd >= 0) {
        flock(g_lock_fd, LOCK_UN);
        close(g_lock_fd);
        g_lock_fd = -1;
    }

    if (g_shutdown_requested) {
        _exit(0);
    }
}
