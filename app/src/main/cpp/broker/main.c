/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Handles node creation, socket binding, and daemon lifecycle.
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
#include <sys/file.h>
#include <sys/resource.h>
#include <signal.h>
#include <errno.h>
#include <time.h>
#include "broker/internal.h"

ClientContext *g_clients_head = NULL;
int g_active_clients = 0;
pthread_mutex_t g_clients_mutex = PTHREAD_MUTEX_INITIALIZER;

int g_bridge_fd = -1;
pthread_mutex_t g_bridge_tx_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_bridge_cond = PTHREAD_COND_INITIALIZER;

static int g_lock_fd = -1;
static int g_server_fd = -1;
static JavaVM *g_jvm = NULL;
static jclass g_daemon_entry_class = NULL;
static jmethodID g_request_wake_mid = NULL;

static const BrokerSubsystemOps *g_subsystems[MAX_BROKER_SUBSYSTEMS];
static int g_subsystem_count = 0;

int broker_register_subsystem(const BrokerSubsystemOps *ops) {
    if (!ops || g_subsystem_count >= MAX_BROKER_SUBSYSTEMS) {
        return -1;
    }
    g_subsystems[g_subsystem_count++] = ops;
    return 0;
}

void broker_subsystems_init_nodes(const char *base_dir) {
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->init_nodes) {
            g_subsystems[i]->init_nodes(base_dir);
        }
    }
}

void broker_subsystems_cleanup_nodes(const char *base_dir) {
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->cleanup_nodes) {
            g_subsystems[i]->cleanup_nodes(base_dir);
        }
    }
}

int broker_subsystems_get_socket_path(const char *base_dir, char *out_path, size_t max_len) {
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->get_socket_path &&
            g_subsystems[i]->get_socket_path(base_dir, out_path, max_len) == 0) {
            return 0;
        }
    }
    return -1;
}

void broker_subsystems_init_watchdog(void) {
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->init_watchdog) {
            g_subsystems[i]->init_watchdog();
        }
    }
}

int broker_subsystems_validate_index(int device_index) {
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->validate_device_index &&
            g_subsystems[i]->validate_device_index(device_index) == 0) {
            return 0;
        }
    }
    return -1;
}

int broker_subsystems_handle_command(ClientContext *ctx, uint32_t cmd, const void *payload, size_t payload_len) {
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->handle_command) {
            int rc = g_subsystems[i]->handle_command(ctx, cmd, payload, payload_len);
            if (rc != 0) {
                return rc;
            }
        }
    }
    return 0;
}

void broker_subsystems_on_bridge_reply(ClientContext *ctx, uint32_t cmd, const void *req_payload, size_t req_len,
                                       int32_t resp_status, const void *resp_payload, size_t resp_len) {
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->on_bridge_reply) {
            g_subsystems[i]->on_bridge_reply(ctx, cmd, req_payload, req_len,
                                             resp_status, resp_payload, resp_len);
        }
    }
}

void broker_subsystems_handle_disconnect(ClientContext *ctx) {
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->handle_disconnect) {
            g_subsystems[i]->handle_disconnect(ctx);
        }
    }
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

int broker_ensure_bridge(void) {
    pthread_mutex_lock(&g_bridge_tx_mutex);
    if (g_bridge_fd >= 0) {
        pthread_mutex_unlock(&g_bridge_tx_mutex);
        return 0;
    }

    printf("[Broker] Bridge connection offline. Requesting on-demand APK wake...\n");
    broker_trigger_wake();

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 4; // 4-second timeout for Android to start service

    while (g_bridge_fd == -1) {
        int rc = pthread_cond_timedwait(&g_bridge_cond, &g_bridge_tx_mutex, &ts);
        if (rc != 0 && g_bridge_fd == -1) {
            printf("[Broker] APK wake timeout after 4s.\n");
            pthread_mutex_unlock(&g_bridge_tx_mutex);
            return -1;
        }
    }

    pthread_mutex_unlock(&g_bridge_tx_mutex);
    return 0;
}

void* router_thread_func(void* arg) {
    int bridge_fd = (int)(intptr_t)arg;

    while (1) {
        IpcInboundHeader hdr;
        struct msghdr msg = {0};
        struct iovec iov[1] = {{ &hdr, sizeof(IpcInboundHeader) }};
        msg.msg_iov = iov; msg.msg_iovlen = 1;

        char cmsg_buf[CMSG_SPACE(32 * sizeof(int))] = {0};
        msg.msg_control = cmsg_buf; msg.msg_controllen = sizeof(cmsg_buf);

        if (recvmsg(bridge_fd, &msg, MSG_WAITALL) <= 0) goto bridge_died;

        int fds[32]; int fd_count = 0;
        struct cmsghdr *cmsg;
        for (cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
                fd_count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                memcpy(fds, CMSG_DATA(cmsg), fd_count * sizeof(int));
                break;
            }
        }

        char temp_payload[MAX_PAYLOAD];
        if (hdr.payload_size > 0) {
            int remaining = hdr.payload_size;
            int offset = 0;
            while (remaining > 0) {
                int r = read(bridge_fd, temp_payload + offset, remaining);
                if (r <= 0) {
                    for (int i = 0; i < fd_count; i++) close(fds[i]);
                    goto bridge_died;
                }
                remaining -= r; offset += r;
            }
        }

        pthread_mutex_lock(&g_clients_mutex);
        ClientContext *ctx = NULL;
        for (ClientContext *cur = g_clients_head; cur != NULL; cur = cur->next) {
            if (cur->client_fd == (int)hdr.client_fd) {
                ctx = cur;
                break;
            }
        }

        if (ctx) {
            pthread_mutex_lock(&ctx->lock);
            ctx->resp_status = hdr.ipc_status;
            ctx->resp_size = hdr.payload_size;
            if (hdr.payload_size > 0) memcpy(ctx->resp_payload, temp_payload, hdr.payload_size);
            if (fd_count > 0) {
                memcpy(ctx->received_fds, fds, fd_count * sizeof(int));
                ctx->fd_count = fd_count;
                ctx->fd_send_index = 0;
            }
            ctx->response_ready = 1;
            pthread_cond_signal(&ctx->cond);
            pthread_mutex_unlock(&ctx->lock);
        } else {
            for (int i = 0; i < fd_count; i++) close(fds[i]);
        }
        pthread_mutex_unlock(&g_clients_mutex);
    }

bridge_died:
    printf("[Broker] Bridge connection lost!\n");

    pthread_mutex_lock(&g_bridge_tx_mutex);
    /* Bail out if nativeGetUds() already reconnected and superseded this instance */
    if (g_bridge_fd != bridge_fd) {
        pthread_mutex_unlock(&g_bridge_tx_mutex);
        return NULL;
    }
    close(g_bridge_fd);
    g_bridge_fd = -1;
    pthread_mutex_unlock(&g_bridge_tx_mutex);

    pthread_mutex_lock(&g_clients_mutex);
    for (ClientContext *cur = g_clients_head; cur != NULL; cur = cur->next) {
        pthread_mutex_lock(&cur->lock);
        cur->fatal_error = 1;
        cur->response_ready = 1;
        pthread_cond_signal(&cur->cond);
        pthread_mutex_unlock(&cur->lock);
    }
    pthread_mutex_unlock(&g_clients_mutex);
    return NULL;
}

static void daemon_signal_handler(int sig) {
    const char* base_dir = vsouchi_get_vdev_path();

    if (g_bridge_fd >= 0) {
        IpcOutboundHeader hdr = { .client_fd = 0, .cmd = CMD_DISCONNECT };
        write(g_bridge_fd, &hdr, sizeof(hdr));
        close(g_bridge_fd);
        g_bridge_fd = -1;
    }

    if (g_server_fd >= 0) {
        close(g_server_fd);
        g_server_fd = -1;
    }

    broker_subsystems_cleanup_nodes(base_dir);

    char path[VSOUCHI_PATH_MAX];
    snprintf(path, sizeof(path), "%s/vsouchi.pid", base_dir);
    unlink(path);

    if (g_lock_fd >= 0) {
        flock(g_lock_fd, LOCK_UN);
        close(g_lock_fd);
        g_lock_fd = -1;
    }

    _exit(0);
}

JNIEXPORT jint JNICALL Java_io_github_lumaparallax_vsouchi_DaemonEntry_nativeGetUds(JNIEnv *env, jclass clazz) {
    pthread_mutex_lock(&g_bridge_tx_mutex);
    if (g_bridge_fd >= 0) {
        close(g_bridge_fd);
        g_bridge_fd = -1;
    }

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
        pthread_mutex_unlock(&g_bridge_tx_mutex);
        return -1;
    }
    g_bridge_fd = sv[0];

    pthread_t router_tid;
    pthread_create(&router_tid, NULL, router_thread_func, (void*)(intptr_t)sv[0]);
    pthread_detach(router_tid);

    pthread_cond_broadcast(&g_bridge_cond);
    pthread_mutex_unlock(&g_bridge_tx_mutex);

    printf("[Broker] Reconnected to vSouchi Android App (Bridge FD %d)!\n", g_bridge_fd);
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

    char pid_path[VSOUCHI_PATH_MAX];
    snprintf(pid_path, sizeof(pid_path), "%s/vsouchi.pid", base_dir);
    FILE *pf = fopen(pid_path, "w");
    if (pf) {
        fprintf(pf, "%d\n", getpid());
        fclose(pf);
    }

    signal(SIGTERM, daemon_signal_handler);
    signal(SIGINT, daemon_signal_handler);
    signal(SIGHUP, daemon_signal_handler);

    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    broker_subsystems_init_nodes(base_dir);

    char sock_path[VSOUCHI_PATH_MAX];
    if (broker_subsystems_get_socket_path(base_dir, sock_path, sizeof(sock_path)) < 0) {
        _exit(1);
    }
    unlink(sock_path);

    int server_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    g_server_fd = server_fd;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);

    bind(server_fd, (struct sockaddr*)&addr, sizeof(addr));
    listen(server_fd, 10);

    printf("[vSouchi] Daemon started (PID %d)\n", getpid());
    printf("[vSouchi] Virtual Node: %s\n", sock_path);
    fflush(stdout);

    broker_subsystems_init_watchdog();
    int max_clients = get_max_clients_limit();

    while (1) {
        int new_fd = accept(server_fd, NULL, NULL);
        if (new_fd >= 0) {
            pthread_mutex_lock(&g_clients_mutex);
            ClientContext *ctx = NULL;
            if (g_active_clients < max_clients) {
                ctx = (ClientContext *)calloc(1, sizeof(ClientContext));
                if (ctx) {
                    ctx->client_fd = new_fd;
                    ctx->video_index = -1;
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

    close(server_fd);
    g_server_fd = -1;
    broker_subsystems_cleanup_nodes(base_dir);
}
