/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Dynamic runtime registry for backend provider channels and subsystem virtual nodes.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>
#include "broker/internal.h"

static const BrokerSubsystemManager *g_managers[MAX_BROKER_SUBSYSTEMS];
static int g_manager_count = 0;

static ProviderContext *g_providers[MAX_BROKER_PROVIDERS];
static VirtualNodeEntry *g_nodes[MAX_BROKER_NODES];
static pthread_mutex_t g_registry_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_registry_cond = PTHREAD_COND_INITIALIZER;

static char g_base_dir[VSOUCHI_PATH_MAX] = "/tmp/vdev";
static int g_wake_efd = -1;

static void notify_listener_loop(void) {
    if (g_wake_efd >= 0) {
        uint64_t val = 1;
        ssize_t ignored = write(g_wake_efd, &val, sizeof(val));
        (void)ignored;
    }
}

static void fail_clients_for_provider(uint32_t provider_id) {
    pthread_mutex_lock(&g_clients_mutex);
    for (ClientContext *cur = g_clients_head; cur != NULL; cur = cur->next) {
        pthread_mutex_lock(&cur->lock);
        if (cur->provider && cur->provider->provider_id == provider_id) {
            cur->fatal_error = 1;
            cur->response_ready = 1;
            pthread_cond_signal(&cur->cond);
        }
        pthread_mutex_unlock(&cur->lock);
    }
    pthread_mutex_unlock(&g_clients_mutex);
}

static void fail_clients_for_node(VirtualNodeEntry *target) {
    pthread_mutex_lock(&g_clients_mutex);
    for (ClientContext *cur = g_clients_head; cur != NULL; cur = cur->next) {
        if (cur->node == target) {
            pthread_mutex_lock(&cur->lock);
            cur->fatal_error = 1;
            cur->response_ready = 1;
            pthread_cond_signal(&cur->cond);
            pthread_mutex_unlock(&cur->lock);
        }
    }
    pthread_mutex_unlock(&g_clients_mutex);
}

static void destroy_provider_struct(ProviderContext *p) {
    if (!p) return;
    pthread_mutex_lock(&p->tx_mutex);
    if (p->stream_fd >= 0) {
        close(p->stream_fd);
        p->stream_fd = -1;
    }
    pthread_mutex_unlock(&p->tx_mutex);
    pthread_mutex_destroy(&p->tx_mutex);
    free(p);
}

static void destroy_node_struct(VirtualNodeEntry *node) {
    if (!node) return;
    if (!node->torn_down && node->manager && node->manager->teardown_node) {
        node->manager->teardown_node(g_base_dir, node);
        node->torn_down = 1;
    }
    if (node->listen_fd >= 0) {
        close(node->listen_fd);
        node->listen_fd = -1;
    }
    if (node->manager && node->manager->destroy_node_state) {
        node->manager->destroy_node_state(node);
    }
    pthread_mutex_destroy(&node->lock);
    free(node);
}

int broker_register_manager(const BrokerSubsystemManager *manager) {
    if (!manager || manager->subsystem_id == SUBSYSTEM_ID_NONE ||
        !manager->materialize_node || !manager->teardown_node || !manager->validate_node_index) {
        return -1;
    }
    if (g_manager_count >= MAX_BROKER_SUBSYSTEMS) {
        return -1;
    }
    for (int i = 0; i < g_manager_count; i++) {
        if (g_managers[i]->subsystem_id == manager->subsystem_id) {
            return -1;
        }
    }
    g_managers[g_manager_count++] = manager;
    return 0;
}

const BrokerSubsystemManager *broker_get_manager(uint32_t subsystem_id) {
    for (int i = 0; i < g_manager_count; i++) {
        if (g_managers[i]->subsystem_id == subsystem_id) {
            return g_managers[i];
        }
    }
    return NULL;
}

void broker_registry_init(const char *base_dir) {
    pthread_mutex_lock(&g_registry_mutex);
    if (base_dir && base_dir[0] != '\0') {
        snprintf(g_base_dir, sizeof(g_base_dir), "%s", base_dir);
    }
    if (g_wake_efd < 0) {
        g_wake_efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    }
    pthread_mutex_unlock(&g_registry_mutex);
}

const char *broker_registry_get_base_dir(void) {
    return g_base_dir;
}

int broker_create_node_listener(const char *sock_path) {
    if (!sock_path) return -1;
    unlink(sock_path);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, 16) < 0) {
        close(fd);
        unlink(sock_path);
        return -1;
    }
    return fd;
}

int broker_registry_get_wake_fd(void) {
    return g_wake_efd;
}

void broker_registry_drain_wake_fd(void) {
    if (g_wake_efd >= 0) {
        uint64_t val = 0;
        while (read(g_wake_efd, &val, sizeof(val)) > 0) {
        }
    }
}

int broker_registry_collect_listeners(struct pollfd *pfds, VirtualNodeEntry **out_nodes, int max_pfds) {
    int count = 0;
    pthread_mutex_lock(&g_registry_mutex);
    for (int i = 0; i < MAX_BROKER_NODES && count < max_pfds; i++) {
        VirtualNodeEntry *node = g_nodes[i];
        if (node && node->active && node->listen_fd >= 0) {
            if (out_nodes) {
                node->refcount++;
                out_nodes[count] = node;
            }
            pfds[count].fd = node->listen_fd;
            pfds[count].events = POLLIN;
            pfds[count].revents = 0;
            count++;
        }
    }
    pthread_mutex_unlock(&g_registry_mutex);
    return count;
}

VirtualNodeEntry *broker_registry_retain_by_listen_fd(int listen_fd) {
    if (listen_fd < 0) return NULL;
    VirtualNodeEntry *found = NULL;
    pthread_mutex_lock(&g_registry_mutex);
    for (int i = 0; i < MAX_BROKER_NODES; i++) {
        VirtualNodeEntry *node = g_nodes[i];
        if (node && node->active && node->listen_fd == listen_fd) {
            node->refcount++;
            found = node;
            break;
        }
    }
    pthread_mutex_unlock(&g_registry_mutex);
    return found;
}

ProviderContext *broker_registry_register_provider(uint32_t subsystem_id, uint32_t provider_id,
                                                   const char *name, int stream_fd) {
    if (stream_fd < 0 || !broker_get_manager(subsystem_id)) {
        return NULL;
    }

    ProviderContext *np = (ProviderContext *)calloc(1, sizeof(ProviderContext));
    if (!np) return NULL;

    np->provider_id = provider_id;
    np->subsystem_id = subsystem_id;
    if (name) {
        snprintf(np->name, sizeof(np->name), "%s", name);
    }
    np->stream_fd = stream_fd;
    pthread_mutex_init(&np->tx_mutex, NULL);
    np->refcount = 2; // 1 for registry slot + 1 returned to caller (provider router thread)
    np->active = 1;

    ProviderContext *old = NULL;
    int old_release = 0;

    pthread_mutex_lock(&g_registry_mutex);
    int free_slot = -1;
    for (int i = 0; i < MAX_BROKER_PROVIDERS; i++) {
        if (g_providers[i] && g_providers[i]->provider_id == provider_id) {
            old = g_providers[i];
            old->active = 0;
            old->refcount--;
            if (old->refcount <= 0) {
                old_release = 1;
            }
            g_providers[i] = np;
            free_slot = i;
            break;
        }
        if (!g_providers[i] && free_slot < 0) {
            free_slot = i;
        }
    }
    if (free_slot >= 0 && g_providers[free_slot] != np) {
        g_providers[free_slot] = np;
    }
    if (free_slot >= 0) {
        pthread_cond_broadcast(&g_registry_cond);
    }
    pthread_mutex_unlock(&g_registry_mutex);

    if (free_slot < 0) {
        pthread_mutex_destroy(&np->tx_mutex);
        free(np);
        return NULL;
    }

    if (old) {
        pthread_mutex_lock(&old->tx_mutex);
        if (old->stream_fd >= 0) {
            shutdown(old->stream_fd, SHUT_RDWR);
        }
        pthread_mutex_unlock(&old->tx_mutex);
        if (old_release) {
            destroy_provider_struct(old);
        }
    }

    return np;
}

void broker_registry_unregister_provider(uint32_t provider_id) {
    ProviderContext *target = NULL;
    int destroy_prov = 0;

    VirtualNodeEntry *teardown_list[MAX_BROKER_NODES];
    int teardown_count = 0;

    pthread_mutex_lock(&g_registry_mutex);
    for (int i = 0; i < MAX_BROKER_PROVIDERS; i++) {
        if (g_providers[i] && g_providers[i]->provider_id == provider_id) {
            target = g_providers[i];
            g_providers[i] = NULL;
            target->active = 0;
            target->refcount--;
            if (target->refcount <= 0) {
                destroy_prov = 1;
            }
            break;
        }
    }

    for (int i = 0; i < MAX_BROKER_NODES; i++) {
        VirtualNodeEntry *node = g_nodes[i];
        if (node && node->active && node->provider_id == provider_id) {
            node->active = 0;
            node->grace_pending = 0;
            teardown_list[teardown_count++] = node;
        }
    }
    pthread_cond_broadcast(&g_registry_cond);
    pthread_mutex_unlock(&g_registry_mutex);

    if (target) {
        pthread_mutex_lock(&target->tx_mutex);
        if (target->stream_fd >= 0) {
            shutdown(target->stream_fd, SHUT_RDWR);
        }
        pthread_mutex_unlock(&target->tx_mutex);
        fail_clients_for_provider(provider_id);
        if (destroy_prov) {
            destroy_provider_struct(target);
        }
    }

    for (int i = 0; i < teardown_count; i++) {
        VirtualNodeEntry *node = teardown_list[i];
        int do_fs_teardown = 0;

        pthread_mutex_lock(&g_registry_mutex);
        if (!node->torn_down) {
            node->torn_down = 1;
            do_fs_teardown = 1;
        }
        pthread_mutex_unlock(&g_registry_mutex);

        if (do_fs_teardown && node->manager && node->manager->teardown_node) {
            node->manager->teardown_node(g_base_dir, node);
        }
        if (node->listen_fd >= 0) {
            shutdown(node->listen_fd, SHUT_RDWR);
        }
        fail_clients_for_node(node);
        broker_registry_release_node(node);
    }

    if (teardown_count > 0) {
        notify_listener_loop();
    }
}

int broker_registry_on_provider_disconnect(uint32_t provider_id) {
    ProviderContext *target = NULL;
    int destroy_prov = 0;

    VirtualNodeEntry *grace_nodes[MAX_BROKER_NODES];
    int grace_count = 0;

    pthread_mutex_lock(&g_registry_mutex);
    for (int i = 0; i < MAX_BROKER_PROVIDERS; i++) {
        if (g_providers[i] && g_providers[i]->provider_id == provider_id && g_providers[i]->active) {
            target = g_providers[i];
            g_providers[i] = NULL;
            target->active = 0;
            target->refcount--;
            if (target->refcount <= 0) {
                destroy_prov = 1;
            }
            break;
        }
    }

    if (target) {
        for (int i = 0; i < MAX_BROKER_NODES; i++) {
            VirtualNodeEntry *node = g_nodes[i];
            if (node && node->active && node->provider_id == provider_id) {
                int already_grace = node->grace_pending;
                node->grace_pending = 1;
                if (!already_grace) {
                    node->refcount++;
                    grace_nodes[grace_count++] = node;
                }
            }
        }
    }
    pthread_mutex_unlock(&g_registry_mutex);

    if (target) {
        pthread_mutex_lock(&target->tx_mutex);
        if (target->stream_fd >= 0) {
            shutdown(target->stream_fd, SHUT_RDWR);
        }
        pthread_mutex_unlock(&target->tx_mutex);
        if (destroy_prov) {
            destroy_provider_struct(target);
        }
    }

    for (int i = 0; i < grace_count; i++) {
        VirtualNodeEntry *node = grace_nodes[i];
        if (node->manager && node->manager->on_provider_disconnect) {
            node->manager->on_provider_disconnect(node);
        }
        broker_registry_release_node(node);
    }

    if (target) {
        fail_clients_for_provider(provider_id);
        return 1;
    }
    return 0;
}

void broker_registry_on_master_disconnect(void) {
    ProviderContext *detached[MAX_BROKER_PROVIDERS];
    int destroy_flags[MAX_BROKER_PROVIDERS];
    int detached_count = 0;

    VirtualNodeEntry *grace_nodes[MAX_BROKER_NODES];
    int grace_count = 0;

    pthread_mutex_lock(&g_registry_mutex);
    for (int i = 0; i < MAX_BROKER_PROVIDERS; i++) {
        if (g_providers[i]) {
            ProviderContext *p = g_providers[i];
            g_providers[i] = NULL;
            p->active = 0;
            p->refcount--;
            detached[detached_count] = p;
            destroy_flags[detached_count] = (p->refcount <= 0) ? 1 : 0;
            detached_count++;
        }
    }

    // Keep registered nodes materialized on disk during transient bridge disconnects
    for (int i = 0; i < MAX_BROKER_NODES; i++) {
        VirtualNodeEntry *node = g_nodes[i];
        if (node && node->active) {
            int already_grace = node->grace_pending;
            node->grace_pending = 1;
            if (!already_grace) {
                node->refcount++;
                grace_nodes[grace_count++] = node;
            }
        }
    }
    pthread_mutex_unlock(&g_registry_mutex);

    for (int i = 0; i < detached_count; i++) {
        ProviderContext *p = detached[i];
        pthread_mutex_lock(&p->tx_mutex);
        if (p->stream_fd >= 0) {
            shutdown(p->stream_fd, SHUT_RDWR);
        }
        pthread_mutex_unlock(&p->tx_mutex);
        if (destroy_flags[i]) {
            destroy_provider_struct(p);
        }
    }

    for (int i = 0; i < grace_count; i++) {
        VirtualNodeEntry *node = grace_nodes[i];
        if (node->manager && node->manager->on_provider_disconnect) {
            node->manager->on_provider_disconnect(node);
        }
        broker_registry_release_node(node);
    }

    // Wake any clients currently mid-flight waiting on a reply from the dropped bridge
    pthread_mutex_lock(&g_clients_mutex);
    for (ClientContext *cur = g_clients_head; cur != NULL; cur = cur->next) {
        pthread_mutex_lock(&cur->lock);
        if (cur->waiting_reply) {
            cur->fatal_error = 1;
            cur->response_ready = 1;
            pthread_cond_signal(&cur->cond);
        }
        pthread_mutex_unlock(&cur->lock);
    }
    pthread_mutex_unlock(&g_clients_mutex);
}

ProviderContext *broker_registry_retain_provider(uint32_t provider_id) {
    ProviderContext *found = NULL;
    pthread_mutex_lock(&g_registry_mutex);
    for (int i = 0; i < MAX_BROKER_PROVIDERS; i++) {
        if (g_providers[i] && g_providers[i]->provider_id == provider_id && g_providers[i]->active) {
            g_providers[i]->refcount++;
            found = g_providers[i];
            break;
        }
    }
    pthread_mutex_unlock(&g_registry_mutex);
    return found;
}

ProviderContext *broker_registry_retain_node_provider(VirtualNodeEntry *node) {
    if (!node) return NULL;
    ProviderContext *found = NULL;
    pthread_mutex_lock(&g_registry_mutex);
    if (node->active) {
        uint32_t pid = node->provider_id;
        for (int i = 0; i < MAX_BROKER_PROVIDERS; i++) {
            if (g_providers[i] && g_providers[i]->provider_id == pid && g_providers[i]->active) {
                g_providers[i]->refcount++;
                found = g_providers[i];
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_registry_mutex);
    return found;
}

int broker_registry_wait_for_node_provider(VirtualNodeEntry *node, const struct timespec *abs_timeout) {
    if (!node || !abs_timeout) return -EINVAL;

    pthread_mutex_lock(&g_registry_mutex);
    while (1) {
        if (!node->active) {
            pthread_mutex_unlock(&g_registry_mutex);
            return -ENODEV;
        }

        if (!node->grace_pending) {
            uint32_t pid = node->provider_id;
            for (int i = 0; i < MAX_BROKER_PROVIDERS; i++) {
                if (g_providers[i] && g_providers[i]->provider_id == pid && g_providers[i]->active) {
                    pthread_mutex_unlock(&g_registry_mutex);
                    return 0;
                }
            }
        }

        int rc = pthread_cond_timedwait(&g_registry_cond, &g_registry_mutex, abs_timeout);
        if (rc == ETIMEDOUT) {
            int ready = 0;
            if (node->active && !node->grace_pending) {
                uint32_t pid = node->provider_id;
                for (int i = 0; i < MAX_BROKER_PROVIDERS; i++) {
                    if (g_providers[i] && g_providers[i]->provider_id == pid && g_providers[i]->active) {
                        ready = 1;
                        break;
                    }
                }
            }
            pthread_mutex_unlock(&g_registry_mutex);
            return ready ? 0 : -ETIMEDOUT;
        }
    }
}

void broker_registry_release_provider(ProviderContext *provider) {
    if (!provider) return;
    int destroy = 0;
    pthread_mutex_lock(&g_registry_mutex);
    provider->refcount--;
    if (provider->refcount <= 0) {
        destroy = 1;
    }
    pthread_mutex_unlock(&g_registry_mutex);

    if (destroy) {
        destroy_provider_struct(provider);
    }
}

static int is_node_index_in_use_locked(uint32_t subsystem_id, int node_index) {
    for (int i = 0; i < MAX_BROKER_NODES; i++) {
        VirtualNodeEntry *n = g_nodes[i];
        if (n && n->subsystem_id == subsystem_id && n->node_index == node_index) {
            return 1;
        }
    }
    return 0;
}

int broker_registry_register_node(const IpcNodeDesc *desc, const void *meta, uint32_t meta_size,
                                  int *out_node_index) {
    if (!desc || !out_node_index) return -EINVAL;

    const BrokerSubsystemManager *mgr = broker_get_manager(desc->subsystem_id);
    if (!mgr) return -ENOTSUP;

    if (meta_size > MAX_NODE_META_SIZE) {
        meta_size = MAX_NODE_META_SIZE;
    }

    pthread_mutex_lock(&g_registry_mutex);

    // Verify owning provider is active
    int provider_ok = 0;
    for (int i = 0; i < MAX_BROKER_PROVIDERS; i++) {
        if (g_providers[i] && g_providers[i]->provider_id == desc->provider_id &&
            g_providers[i]->subsystem_id == desc->subsystem_id && g_providers[i]->active) {
            provider_ok = 1;
            break;
        }
    }
    if (!provider_ok) {
        pthread_mutex_unlock(&g_registry_mutex);
        return -ENODEV;
    }

    // Reconcile against an existing grace-period node from a prior bridge session if matched
    for (int i = 0; i < MAX_BROKER_NODES; i++) {
        VirtualNodeEntry *existing = g_nodes[i];
        if (existing && existing->active && existing->grace_pending &&
            existing->subsystem_id == desc->subsystem_id) {
            int match = 0;
            if (desc->bus_info[0] != '\0' && existing->bus_info[0] != '\0') {
                match = (strcmp(existing->bus_info, desc->bus_info) == 0);
            } else if (desc->name[0] != '\0') {
                match = (strcmp(existing->name, desc->name) == 0);
            }
            if (match) {
                existing->provider_id = desc->provider_id;
                existing->grace_pending = 0;
                snprintf(existing->name, sizeof(existing->name), "%s", desc->name);
                snprintf(existing->bus_info, sizeof(existing->bus_info), "%s", desc->bus_info);
                memset(existing->meta, 0, sizeof(existing->meta));
                if (meta && meta_size > 0) {
                    memcpy(existing->meta, meta, meta_size);
                }
                existing->meta_size = meta_size;
                *out_node_index = existing->node_index;
                pthread_cond_broadcast(&g_registry_cond);
                pthread_mutex_unlock(&g_registry_mutex);
                notify_listener_loop();
                return 0;
            }
        }
    }

    // Allocate lowest free node index in subsystem namespace
    int assigned_idx = -1;
    for (int candidate = 0; candidate < MAX_BROKER_NODES; candidate++) {
        if (mgr->validate_node_index(candidate) == 0 &&
            !is_node_index_in_use_locked(desc->subsystem_id, candidate)) {
            assigned_idx = candidate;
            break;
        }
    }
    if (assigned_idx < 0) {
        pthread_mutex_unlock(&g_registry_mutex);
        return -ENOSPC;
    }

    int free_slot = -1;
    for (int i = 0; i < MAX_BROKER_NODES; i++) {
        if (!g_nodes[i]) {
            free_slot = i;
            break;
        }
    }
    if (free_slot < 0) {
        pthread_mutex_unlock(&g_registry_mutex);
        return -ENOSPC;
    }

    VirtualNodeEntry *node = (VirtualNodeEntry *)calloc(1, sizeof(VirtualNodeEntry));
    if (!node) {
        pthread_mutex_unlock(&g_registry_mutex);
        return -ENOMEM;
    }

    node->subsystem_id = desc->subsystem_id;
    node->node_index = assigned_idx;
    node->provider_id = desc->provider_id;
    node->listen_fd = -1;
    snprintf(node->name, sizeof(node->name), "%s", desc->name);
    snprintf(node->bus_info, sizeof(node->bus_info), "%s", desc->bus_info);
    if (meta && meta_size > 0) {
        memcpy(node->meta, meta, meta_size);
    }
    node->meta_size = meta_size;
    node->manager = mgr;
    pthread_mutex_init(&node->lock, NULL);
    node->refcount = 1;
    node->active = 0;
    node->grace_pending = 0;
    node->torn_down = 0;

    g_nodes[free_slot] = node;
    pthread_mutex_unlock(&g_registry_mutex);

    if (mgr->init_node_state && mgr->init_node_state(node) < 0) {
        pthread_mutex_lock(&g_registry_mutex);
        if (g_nodes[free_slot] == node) g_nodes[free_slot] = NULL;
        pthread_mutex_unlock(&g_registry_mutex);
        pthread_mutex_destroy(&node->lock);
        free(node);
        return -ENOMEM;
    }

    if (mgr->materialize_node(g_base_dir, node) < 0) {
        pthread_mutex_lock(&g_registry_mutex);
        if (g_nodes[free_slot] == node) g_nodes[free_slot] = NULL;
        pthread_mutex_unlock(&g_registry_mutex);
        if (mgr->destroy_node_state) {
            mgr->destroy_node_state(node);
        }
        pthread_mutex_destroy(&node->lock);
        free(node);
        return -EIO;
    }

    pthread_mutex_lock(&g_registry_mutex);
    int still_valid = 0;
    for (int i = 0; i < MAX_BROKER_PROVIDERS; i++) {
        if (g_providers[i] && g_providers[i]->provider_id == desc->provider_id &&
            g_providers[i]->subsystem_id == desc->subsystem_id && g_providers[i]->active) {
            still_valid = 1;
            break;
        }
    }
    if (!still_valid) {
        if (g_nodes[free_slot] == node) g_nodes[free_slot] = NULL;
        pthread_mutex_unlock(&g_registry_mutex);
        destroy_node_struct(node);
        return -ENODEV;
    }

    node->active = 1;
    pthread_cond_broadcast(&g_registry_cond);
    pthread_mutex_unlock(&g_registry_mutex);

    *out_node_index = assigned_idx;
    notify_listener_loop();
    return 0;
}

int broker_registry_unregister_node(uint32_t subsystem_id, int node_index) {
    VirtualNodeEntry *target = NULL;
    int do_fs_teardown = 0;

    pthread_mutex_lock(&g_registry_mutex);
    for (int i = 0; i < MAX_BROKER_NODES; i++) {
        VirtualNodeEntry *n = g_nodes[i];
        if (n && n->active && n->subsystem_id == subsystem_id && n->node_index == node_index) {
            n->active = 0;
            n->grace_pending = 0;
            if (!n->torn_down) {
                n->torn_down = 1;
                do_fs_teardown = 1;
            }
            target = n;
            break;
        }
    }
    pthread_mutex_unlock(&g_registry_mutex);

    if (!target) return -ENOENT;

    if (do_fs_teardown && target->manager && target->manager->teardown_node) {
        target->manager->teardown_node(g_base_dir, target);
    }
    if (target->listen_fd >= 0) {
        shutdown(target->listen_fd, SHUT_RDWR);
    }

    fail_clients_for_node(target);
    notify_listener_loop();
    broker_registry_release_node(target);
    return 0;
}

int broker_registry_prune_stale_nodes(uint32_t subsystem_id, uint32_t provider_id) {
    VirtualNodeEntry *teardown_list[MAX_BROKER_NODES];
    int teardown_count = 0;

    pthread_mutex_lock(&g_registry_mutex);
    for (int i = 0; i < MAX_BROKER_NODES; i++) {
        VirtualNodeEntry *n = g_nodes[i];
        if (n && n->active && n->grace_pending &&
            n->subsystem_id == subsystem_id && n->provider_id == provider_id) {
            n->active = 0;
            n->grace_pending = 0;
            teardown_list[teardown_count++] = n;
        }
    }
    if (teardown_count > 0) {
        pthread_cond_broadcast(&g_registry_cond);
    }
    pthread_mutex_unlock(&g_registry_mutex);

    for (int i = 0; i < teardown_count; i++) {
        VirtualNodeEntry *node = teardown_list[i];
        int do_fs_teardown = 0;

        pthread_mutex_lock(&g_registry_mutex);
        if (!node->torn_down) {
            node->torn_down = 1;
            do_fs_teardown = 1;
        }
        pthread_mutex_unlock(&g_registry_mutex);

        if (do_fs_teardown && node->manager && node->manager->teardown_node) {
            node->manager->teardown_node(g_base_dir, node);
        }
        if (node->listen_fd >= 0) {
            shutdown(node->listen_fd, SHUT_RDWR);
        }
        fail_clients_for_node(node);
        broker_registry_release_node(node);
    }

    if (teardown_count > 0) {
        notify_listener_loop();
    }
    return teardown_count;
}

VirtualNodeEntry *broker_registry_retain_node(uint32_t subsystem_id, int node_index) {
    VirtualNodeEntry *found = NULL;
    pthread_mutex_lock(&g_registry_mutex);
    for (int i = 0; i < MAX_BROKER_NODES; i++) {
        VirtualNodeEntry *n = g_nodes[i];
        if (n && n->active && n->subsystem_id == subsystem_id && n->node_index == node_index) {
            n->refcount++;
            found = n;
            break;
        }
    }
    pthread_mutex_unlock(&g_registry_mutex);
    return found;
}

void broker_registry_release_node(VirtualNodeEntry *node) {
    if (!node) return;
    int destroy = 0;
    pthread_mutex_lock(&g_registry_mutex);
    node->refcount--;
    if (node->refcount <= 0) {
        for (int i = 0; i < MAX_BROKER_NODES; i++) {
            if (g_nodes[i] == node) {
                g_nodes[i] = NULL;
                break;
            }
        }
        destroy = 1;
    }
    pthread_mutex_unlock(&g_registry_mutex);

    if (destroy) {
        destroy_node_struct(node);
    }
}

void broker_registry_teardown_all(void) {
    VirtualNodeEntry *snapshot[MAX_BROKER_NODES];
    int count = 0;

    pthread_mutex_lock(&g_registry_mutex);
    for (int i = 0; i < MAX_BROKER_NODES; i++) {
        if (g_nodes[i]) {
            snapshot[count++] = g_nodes[i];
            g_nodes[i] = NULL;
        }
    }
    pthread_mutex_unlock(&g_registry_mutex);

    for (int i = 0; i < count; i++) {
        destroy_node_struct(snapshot[i]);
    }
}

int broker_send_to_provider(uint32_t provider_id, const IpcOutboundHeader *hdr,
                            const void *payload, size_t payload_len) {
    if (!hdr) return -EINVAL;

    ProviderContext *p = broker_registry_retain_provider(provider_id);
    if (!p) return -ENODEV;

    int rc = 0;
    pthread_mutex_lock(&p->tx_mutex);
    if (!p->active || p->stream_fd < 0) {
        rc = -ENODEV;
    } else {
        struct iovec iov[2];
        iov[0].iov_base = (void *)hdr;
        iov[0].iov_len = sizeof(IpcOutboundHeader);
        int iov_cnt = 1;
        if (payload && payload_len > 0) {
            iov[1].iov_base = (void *)payload;
            iov[1].iov_len = payload_len;
            iov_cnt = 2;
        }
        if (writev(p->stream_fd, iov, iov_cnt) <= 0) {
            rc = -EIO;
        }
    }
    pthread_mutex_unlock(&p->tx_mutex);

    broker_registry_release_provider(p);
    return rc;
}
