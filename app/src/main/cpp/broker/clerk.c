/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Provider-scoped routing loop for shim clients. Enforces manager policy and forwards IPC frames.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/uio.h>
#include <sys/socket.h>
#include "broker/internal.h"

void* clerk_thread_func(void* arg) {
    ClientContext *ctx = (ClientContext*)arg;
    int client_fd = ctx->client_fd;

    IpcHandshakePacket hs;
    size_t total_hs = 0;
    char *hs_buf = (char*)&hs;
    while (total_hs < sizeof(IpcHandshakePacket)) {
        ssize_t r = read(client_fd, hs_buf + total_hs, sizeof(IpcHandshakePacket) - total_hs);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) {
            printf("[Broker] Handshake read failed from client FD %d.\n", client_fd);
            goto cleanup;
        }
        total_hs += (size_t)r;
    }

    if (hs.magic != VSOUCHI_IPC_MAGIC) {
        printf("[Broker] Invalid magic 0x%08X from client FD %d (expected 0x%08X).\n",
               hs.magic, client_fd, VSOUCHI_IPC_MAGIC);
        goto cleanup;
    }

    if (hs.version != VSOUCHI_PROTOCOL_VER) {
        printf("[Broker] Protocol version mismatch on FD %d (client 0x%X != broker 0x%X).\n",
               client_fd, hs.version, (uint32_t)VSOUCHI_PROTOCOL_VER);
        int32_t proto_err = -EPROTO;
        ssize_t ignored = write(client_fd, &proto_err, sizeof(int32_t));
        (void)ignored;
        goto cleanup;
    }

    VirtualNodeEntry *node = broker_registry_retain_node(hs.subsystem_id, (int)hs.node_index);
    if (!node) {
        printf("[Broker] Unknown or inactive node (%u:%u) from client FD %d.\n",
               hs.subsystem_id, hs.node_index, client_fd);
        int32_t dev_err = -ENODEV;
        ssize_t ignored = write(client_fd, &dev_err, sizeof(int32_t));
        (void)ignored;
        goto cleanup;
    }

    ctx->subsystem_id = hs.subsystem_id;
    ctx->node_index = (int)hs.node_index;
    ctx->node = node;

    int32_t ack = 0;
    if (write(client_fd, &ack, sizeof(int32_t)) <= 0) {
        goto cleanup;
    }

    while (1) {
        char buf[MAX_PAYLOAD];
        ssize_t n = read(client_fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            goto cleanup;
        }

        // Catch Shim's raw FD ACK 'R' to securely trigger kernel-level FD transfer
        if (n == 1 && buf[0] == 'R') {
            int fd_to_send = -1;
            pthread_mutex_lock(&ctx->lock);
            if (ctx->fd_send_index < ctx->fd_count) {
                fd_to_send = ctx->received_fds[ctx->fd_send_index++];
            }
            pthread_mutex_unlock(&ctx->lock);

            if (fd_to_send >= 0) {
                struct msghdr out_msg = {0};
                char dummy = 'R';
                struct iovec out_iov[1] = {{ &dummy, 1 }};
                char out_cmsg_buf[CMSG_SPACE(sizeof(int))] = {0};
                out_msg.msg_iov = out_iov;
                out_msg.msg_iovlen = 1;
                out_msg.msg_control = out_cmsg_buf;
                out_msg.msg_controllen = sizeof(out_cmsg_buf);

                struct cmsghdr *out_cmsg = CMSG_FIRSTHDR(&out_msg);
                out_cmsg->cmsg_level = SOL_SOCKET;
                out_cmsg->cmsg_type = SCM_RIGHTS;
                out_cmsg->cmsg_len = CMSG_LEN(sizeof(int));
                *((int *)CMSG_DATA(out_cmsg)) = fd_to_send;

                ssize_t ignored = sendmsg(client_fd, &out_msg, 0);
                (void)ignored;
                close(fd_to_send);
            }
            continue;
        }

        if ((size_t)n >= sizeof(uint32_t)) {
            uint32_t cmd = *(uint32_t*)buf;
            const void *payload = buf + sizeof(uint32_t);
            size_t payload_len = (size_t)n - sizeof(uint32_t);

            if (!broker_node_is_live(node)) {
                int32_t enodev = -ENODEV;
                ssize_t ignored = write(client_fd, &enodev, sizeof(int32_t));
                (void)ignored;
                break;
            }

            if (node->manager && node->manager->handle_command) {
                int sub_rc = node->manager->handle_command(ctx, node, cmd, payload, payload_len);
                if (sub_rc != 0) {
                    continue;
                }
            }

            ProviderContext *prov = broker_registry_retain_node_provider(node);
            if (!prov) {
                if (broker_ensure_bridge(node) < 0) {
                    if (node->manager && node->manager->on_bridge_reply) {
                        node->manager->on_bridge_reply(ctx, node, cmd, payload, payload_len,
                                                       -ENODEV, NULL, 0);
                    }
                    int32_t enodev = -ENODEV;
                    ssize_t ignored = write(client_fd, &enodev, sizeof(int32_t));
                    (void)ignored;
                    continue;
                }
                prov = broker_registry_retain_node_provider(node);
                if (!prov) {
                    if (node->manager && node->manager->on_bridge_reply) {
                        node->manager->on_bridge_reply(ctx, node, cmd, payload, payload_len,
                                                       -ENODEV, NULL, 0);
                    }
                    int32_t enodev = -ENODEV;
                    ssize_t ignored = write(client_fd, &enodev, sizeof(int32_t));
                    (void)ignored;
                    continue;
                }
            }

            pthread_mutex_lock(&ctx->lock);
            ctx->provider = prov;
            ctx->waiting_reply = 1;
            ctx->response_ready = 0;
            ctx->fatal_error = 0;
            pthread_mutex_unlock(&ctx->lock);

            IpcOutboundHeader hdr = {
                .subsystem_id = ctx->subsystem_id,
                .node_index   = (uint32_t)ctx->node_index,
                .client_fd    = (uint32_t)client_fd,
                .cmd          = cmd,
                .payload_size = (uint32_t)payload_len
            };

            if (broker_send_to_provider(prov->provider_id, &hdr, payload, payload_len) < 0) {
                pthread_mutex_lock(&ctx->lock);
                ctx->waiting_reply = 0;
                ctx->provider = NULL;
                pthread_mutex_unlock(&ctx->lock);

                if (node->manager && node->manager->on_bridge_reply) {
                    node->manager->on_bridge_reply(ctx, node, cmd, payload, payload_len,
                                                   -ENODEV, NULL, 0);
                }

                broker_registry_release_provider(prov);
                int32_t enodev = -ENODEV;
                ssize_t ignored = write(client_fd, &enodev, sizeof(int32_t));
                (void)ignored;
                continue;
            }

            pthread_mutex_lock(&ctx->lock);
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 4;

            int timed_out = 0;
            while (!ctx->response_ready && !ctx->fatal_error) {
                int rc = pthread_cond_timedwait(&ctx->cond, &ctx->lock, &ts);
                if (rc == ETIMEDOUT && !ctx->response_ready) {
                    timed_out = 1;
                    break;
                }
            }

            ctx->waiting_reply = 0;
            ctx->provider = NULL;

            if (timed_out) {
                pthread_mutex_unlock(&ctx->lock);

                if (node->manager && node->manager->on_bridge_reply) {
                    node->manager->on_bridge_reply(ctx, node, cmd, payload, payload_len,
                                                   -ETIMEDOUT, NULL, 0);
                }

                IpcProviderDesc reset_desc;
                memset(&reset_desc, 0, sizeof(reset_desc));
                reset_desc.subsystem_id = prov->subsystem_id;
                reset_desc.provider_id = prov->provider_id;
                snprintf(reset_desc.name, sizeof(reset_desc.name), "%s", prov->name);

                if (broker_registry_on_provider_disconnect(prov)) {
                    broker_send_ctrl_event(CTRL_RESET_PROVIDER, -ETIMEDOUT, &reset_desc, sizeof(reset_desc));
                }
                broker_registry_release_provider(prov);

                int32_t etimedout = -ETIMEDOUT;
                ssize_t ignored = write(client_fd, &etimedout, sizeof(int32_t));
                (void)ignored;
                continue;
            }

            if (ctx->fatal_error) {
                pthread_mutex_unlock(&ctx->lock);
                if (node->manager && node->manager->on_bridge_reply) {
                    node->manager->on_bridge_reply(ctx, node, cmd, payload, payload_len,
                                                   -ENODEV, NULL, 0);
                }
                broker_registry_release_provider(prov);

                int32_t enodev = -ENODEV;
                ssize_t ignored = write(client_fd, &enodev, sizeof(int32_t));
                (void)ignored;
                break;
            }

            if (node->manager && node->manager->on_bridge_reply) {
                node->manager->on_bridge_reply(ctx, node, cmd, payload, payload_len,
                                               ctx->resp_status, ctx->resp_payload, ctx->resp_size);
            }

            struct iovec riov[2];
            riov[0].iov_base = &ctx->resp_status;
            riov[0].iov_len = sizeof(int32_t);
            riov[1].iov_base = ctx->resp_payload;
            riov[1].iov_len = ctx->resp_size;
            ssize_t ignored = writev(client_fd, riov, (ctx->resp_size > 0) ? 2 : 1);
            (void)ignored;

            ctx->response_ready = 0;
            pthread_mutex_unlock(&ctx->lock);
            broker_registry_release_provider(prov);
        }
    }

cleanup:
    printf("[Broker] Shim (FD %d) cleaned up.\n", client_fd);
    if (ctx->node && ctx->node->manager && ctx->node->manager->handle_disconnect) {
        ctx->node->manager->handle_disconnect(ctx, ctx->node);
    }

    pthread_mutex_lock(&g_clients_mutex);
    if (ctx->prev) ctx->prev->next = ctx->next;
    else g_clients_head = ctx->next;
    if (ctx->next) ctx->next->prev = ctx->prev;
    g_active_clients--;
    pthread_mutex_unlock(&g_clients_mutex);

    pthread_mutex_lock(&ctx->lock);
    for (int i = ctx->fd_send_index; i < ctx->fd_count; i++) {
        if (ctx->received_fds[i] >= 0) {
            close(ctx->received_fds[i]);
            ctx->received_fds[i] = -1;
        }
    }
    ctx->fd_count = 0;
    ctx->fd_send_index = 0;
    pthread_mutex_unlock(&ctx->lock);

    if (ctx->node) {
        broker_registry_release_node(ctx->node);
        ctx->node = NULL;
    }

    pthread_mutex_destroy(&ctx->lock);
    pthread_cond_destroy(&ctx->cond);
    close(client_fd);
    free(ctx);
    return NULL;
}
