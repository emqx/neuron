/**
 * NEURON IIoT System for Industry 4.0
 * Copyright (C) 2020-2022 EMQ Technologies Co., Ltd All rights reserved.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 3 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 **/

#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include "utils/http.h"
#include "utils/log.h"
#include "utils/time.h"

#include "otel/otel_manager.h"

#include "adapter.h"
#include "adapter_internal.h"
#include "base/msg_internal.h"
#include "driver/driver_internal.h"
#include "errcodes.h"
#include "persist/persist.h"
#include "plugin.h"
#include "storage.h"

void adapter_msg_q_exit(adapter_msg_q_t *q);

static void *adapter_consumer(void *arg);
static int   adapter_trans_data(enum neu_event_io_type type, int fd,
                                void *usr_data);
static int   adapter_loop(enum neu_event_io_type type, int fd, void *usr_data);
static int   adapter_command(neu_adapter_t *adapter, neu_reqresp_head_t header,
                             void *data);
static int adapter_response(neu_adapter_t *adapter, neu_reqresp_head_t *header,
                            void *data);
static int adapter_responseto(neu_adapter_t *     adapter,
                              neu_reqresp_head_t *header, void *data,
                              struct sockaddr_un dst);
static int adapter_register_metric(neu_adapter_t *adapter, const char *name,
                                   const char *help, neu_metric_type_e type,
                                   uint64_t init);
static int adapter_update_metric(neu_adapter_t *adapter,
                                 const char *metric_name, uint64_t n,
                                 const char *group);
inline static void reply(neu_adapter_t *adapter, neu_reqresp_head_t *header,
                         void *data);
inline static void notify_monitor(neu_adapter_t *    adapter,
                                  neu_reqresp_type_e event, void *data);

typedef struct {
    neu_msg_t *        msg;
    neu_reqresp_type_e req_type;
    void *             ctx;
} adapter_pending_entry_t;

static UT_icd adapter_pending_msg_icd = { sizeof(adapter_pending_entry_t), NULL,
                                          NULL, NULL };

static bool adapter_command_expects_reply(neu_reqresp_type_e type)
{
    const char *name = neu_reqresp_type_string(type);
    size_t      len  = strlen(name);

    if (strncmp(name, "NEU_RESP_", strlen("NEU_RESP_")) == 0 ||
        strncmp(name, "NEU_REQRESP_", strlen("NEU_REQRESP_")) == 0) {
        return false;
    }
    if (len >= strlen("_EVENT") &&
        strcmp(name + len - strlen("_EVENT"), "_EVENT") == 0) {
        return false;
    }
    switch (type) {
    case NEU_REQ_NODE_INIT:
    case NEU_REQ_NODE_UNINIT:
    case NEU_REQ_UPDATE_NODE_LOG_LEVEL:
        return false;
    default:
        return true;
    }
}

static bool
adapter_specific_response_matches_request(neu_reqresp_type_e req_type,
                                          neu_reqresp_type_e resp_type)
{
    switch (req_type) {
    case NEU_REQ_WRITE_TAG:
    case NEU_REQ_WRITE_TAGS:
    case NEU_REQ_WRITE_GTAGS:
        if (resp_type == NEU_RESP_WRITE_TAGS) {
            return true;
        }
        break;
    case NEU_REQ_UPDATE_GROUP:
        if (resp_type == NEU_RESP_UPDATE_DRIVER_GROUP) {
            return true;
        }
        break;
    default:
        break;
    }

    const char *req_name  = neu_reqresp_type_string(req_type);
    const char *resp_name = neu_reqresp_type_string(resp_type);

    if (req_name == NULL || resp_name == NULL) {
        return false;
    }
    if (strncmp(req_name, "NEU_REQ_", strlen("NEU_REQ_")) != 0 ||
        strncmp(resp_name, "NEU_RESP_", strlen("NEU_RESP_")) != 0) {
        return false;
    }

    return strcmp(req_name + strlen("NEU_REQ_"),
                  resp_name + strlen("NEU_RESP_")) == 0;
}

static bool adapter_response_matches_request(neu_reqresp_type_e req_type,
                                             neu_reqresp_type_e resp_type)
{
    if (resp_type == NEU_RESP_ERROR) {
        return true;
    }

    return adapter_specific_response_matches_request(req_type, resp_type);
}

static bool adapter_begin_uninit(neu_adapter_t *adapter)
{
    bool first = false;

    pthread_mutex_lock(&adapter->pending_mtx);
    if (!adapter->uninit_waiting) {
        adapter->uninit_waiting = true;
        first                   = true;
    }
    pthread_mutex_unlock(&adapter->pending_mtx);

    return first;
}

static void adapter_reply_uninit_duplicate(neu_adapter_t *adapter,
                                           neu_msg_t *    msg)
{
    neu_reqresp_head_t *header = neu_msg_get_header(msg);
    neu_resp_error_t    error  = { .error = NEU_ERR_IS_BUSY };

    neu_msg_exchange(header);
    header->type = NEU_RESP_ERROR;
    snprintf(header->sender, sizeof(header->sender), "%s", adapter->name);
    neu_msg_gen(header, &error);

    int ret = neu_send_msg(adapter->control_fd, msg);
    if (0 != ret) {
        nlog_error(
            "adapter: %s send duplicate uninit response failed, errno: %s(%d)",
            adapter->name, strerror(errno), errno);
        neu_msg_free(msg);
    }
}

static bool adapter_pending_msg_add(neu_adapter_t *adapter, neu_msg_t *msg,
                                    neu_reqresp_type_e req_type, void *ctx)
{
    adapter_pending_entry_t entry = {
        .msg      = msg,
        .req_type = req_type,
        .ctx      = ctx,
    };

    pthread_mutex_lock(&adapter->pending_mtx);
    if (adapter->uninit_waiting) {
        pthread_mutex_unlock(&adapter->pending_mtx);
        return false;
    }
    utarray_push_back(adapter->pending_msgs, &entry);
    pthread_mutex_unlock(&adapter->pending_mtx);

    return true;
}

static void adapter_pending_msg_remove(neu_adapter_t *adapter, neu_msg_t *msg,
                                       neu_reqresp_type_e resp_type,
                                       void *             resp_ctx)
{
    if (msg == NULL) {
        return;
    }

    pthread_mutex_lock(&adapter->pending_mtx);
    for (unsigned i = 0; i < utarray_len(adapter->pending_msgs); ++i) {
        adapter_pending_entry_t *entry =
            (adapter_pending_entry_t *) utarray_eltptr(adapter->pending_msgs,
                                                       i);
        if (entry != NULL && entry->msg == msg) {
            utarray_erase(adapter->pending_msgs, i, 1);
            pthread_mutex_unlock(&adapter->pending_mtx);
            return;
        }
    }

    /* Some plugins reply with a new message via neu_plugin_op() instead of
     * reusing the request message. Prefer a context match with a concrete
     * request/response mapping, then fall back to context and type matching. */
    if (resp_ctx != NULL) {
        for (unsigned i = 0; i < utarray_len(adapter->pending_msgs); ++i) {
            adapter_pending_entry_t *entry =
                (adapter_pending_entry_t *) utarray_eltptr(
                    adapter->pending_msgs, i);
            if (entry != NULL && entry->ctx == resp_ctx &&
                adapter_specific_response_matches_request(entry->req_type,
                                                          resp_type)) {
                utarray_erase(adapter->pending_msgs, i, 1);
                pthread_mutex_unlock(&adapter->pending_mtx);
                return;
            }
        }

        for (unsigned i = 0; i < utarray_len(adapter->pending_msgs); ++i) {
            adapter_pending_entry_t *entry =
                (adapter_pending_entry_t *) utarray_eltptr(
                    adapter->pending_msgs, i);
            if (entry != NULL && entry->ctx == resp_ctx &&
                adapter_response_matches_request(entry->req_type, resp_type)) {
                utarray_erase(adapter->pending_msgs, i, 1);
                pthread_mutex_unlock(&adapter->pending_mtx);
                return;
            }
        }
    }

    for (unsigned i = 0; i < utarray_len(adapter->pending_msgs); ++i) {
        adapter_pending_entry_t *entry =
            (adapter_pending_entry_t *) utarray_eltptr(adapter->pending_msgs,
                                                       i);
        if (entry != NULL &&
            adapter_response_matches_request(entry->req_type, resp_type)) {
            utarray_erase(adapter->pending_msgs, i, 1);
            break;
        }
    }
    pthread_mutex_unlock(&adapter->pending_mtx);
}

static size_t adapter_pending_msg_count(neu_adapter_t *adapter)
{
    size_t n = 0;

    pthread_mutex_lock(&adapter->pending_mtx);
    n = utarray_len(adapter->pending_msgs);
    pthread_mutex_unlock(&adapter->pending_mtx);

    return n;
}

/* The adapter event thread is the only reader of control_fd and
 * trans_data_fd, so drain pending responses here before plugin uninit. */
static void adapter_wait_pending_before_uninit(neu_adapter_t *adapter)
{
    uint64_t deadline      = neu_time_ms() + 5000;
    bool     poll_trans_fd = adapter->trans_data_io != NULL;

    while (1) {
        bool    has_pending = adapter_pending_msg_count(adapter) > 0;
        int64_t remain      = (int64_t) deadline - (int64_t) neu_time_ms();

        if (remain <= 0) {
            break;
        }

        bool use_trans_fd = poll_trans_fd && has_pending;

        struct pollfd fds[2] = {
            { .fd = adapter->control_fd, .events = POLLIN },
            { .fd     = use_trans_fd ? adapter->trans_data_fd : -1,
              .events = POLLIN },
        };
        nfds_t nfds    = use_trans_fd ? 2 : 1;
        int    timeout = has_pending ? (int) remain : 0;

        int ret = poll(fds, nfds, timeout);
        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            }
            nlog_warn("adapter: %s poll pending failed, errno: %s(%d)",
                      adapter->name, strerror(errno), errno);
            break;
        }
        if (ret == 0) {
            break;
        }

        bool progressed = false;

        if (fds[0].revents & POLLIN) {
            adapter_loop(NEU_EVENT_IO_READ, adapter->control_fd, adapter);
            progressed = true;
        }
        if (fds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) {
            nlog_warn("adapter: %s control fd closed while draining pending",
                      adapter->name);
            break;
        }

        if (nfds == 2) {
            if (fds[1].revents & POLLIN) {
                adapter_trans_data(NEU_EVENT_IO_READ, adapter->trans_data_fd,
                                   adapter);
                progressed = true;
            }
            if (fds[1].revents & (POLLHUP | POLLERR | POLLNVAL)) {
                nlog_warn("adapter: %s trans_data fd error, stop polling it",
                          adapter->name);
                poll_trans_fd = false;
                progressed    = true;
            }
        }

        if (!progressed) {
            break;
        }
    }

    size_t left = adapter_pending_msg_count(adapter);
    if (left > 0) {
        nlog_warn("adapter: %s wait pending messages timeout, left: %zu",
                  adapter->name, left);
    }
}

static void dedup_add_tag_results_by_index(neu_resp_add_tag_t *resp)
{
    if (resp == NULL || resp->results == NULL) {
        return;
    }

    size_t n_results = utarray_len(resp->results);
    if (n_results < 2) {
        return;
    }

    for (size_t i = 0; i < n_results; i++) {
        neu_resp_tag_op_result_t *current =
            (neu_resp_tag_op_result_t *) utarray_eltptr(resp->results, i);
        if (current == NULL) {
            continue;
        }

        for (size_t j = i + 1; j < n_results;) {
            neu_resp_tag_op_result_t *candidate =
                (neu_resp_tag_op_result_t *) utarray_eltptr(resp->results, j);
            if (candidate != NULL && candidate->index == current->index) {
                utarray_erase(resp->results, j, 1);
                n_results--;
                continue;
            }
            j++;
        }
    }
}

static const adapter_callbacks_t callback_funs = {
    .command         = adapter_command,
    .response        = adapter_response,
    .responseto      = adapter_responseto,
    .register_metric = adapter_register_metric,
    .update_metric   = adapter_update_metric,
};

static __thread int create_adapter_error = 0;

#define REGISTER_METRIC(adapter, name, init) \
    adapter_register_metric(adapter, name, name##_HELP, name##_TYPE, init);

#define REGISTER_DRIVER_METRICS(adapter)                     \
    REGISTER_METRIC(adapter, NEU_METRIC_LINK_STATE,          \
                    NEU_NODE_LINK_STATE_DISCONNECTED);       \
    REGISTER_METRIC(adapter, NEU_METRIC_RUNNING_STATE,       \
                    NEU_NODE_RUNNING_STATE_INIT);            \
    REGISTER_METRIC(adapter, NEU_METRIC_LAST_RTT_MS,         \
                    NEU_METRIC_LAST_RTT_MS_MAX);             \
    REGISTER_METRIC(adapter, NEU_METRIC_SEND_BYTES, 0);      \
    REGISTER_METRIC(adapter, NEU_METRIC_RECV_BYTES, 0);      \
    REGISTER_METRIC(adapter, NEU_METRIC_TAGS_TOTAL, 0);      \
    REGISTER_METRIC(adapter, NEU_METRIC_TAG_READS_TOTAL, 0); \
    REGISTER_METRIC(adapter, NEU_METRIC_TAG_READ_ERRORS_TOTAL, 0);

#define REGISTER_APP_METRICS(adapter)                              \
    REGISTER_METRIC(adapter, NEU_METRIC_LINK_STATE,                \
                    NEU_NODE_LINK_STATE_DISCONNECTED);             \
    REGISTER_METRIC(adapter, NEU_METRIC_RUNNING_STATE,             \
                    NEU_NODE_RUNNING_STATE_INIT);                  \
    REGISTER_METRIC(adapter, NEU_METRIC_SEND_MSGS_TOTAL, 0);       \
    REGISTER_METRIC(adapter, NEU_METRIC_SEND_MSG_ERRORS_TOTAL, 0); \
    REGISTER_METRIC(adapter, NEU_METRIC_RECV_MSGS_TOTAL, 0);

int neu_adapter_error()
{
    return create_adapter_error;
}

void neu_adapter_set_error(int error)
{
    create_adapter_error = error;
}

static void *adapter_consumer(void *arg)
{
    neu_adapter_t *adapter = (neu_adapter_t *) arg;

    while (1) {
        neu_msg_t *msg = NULL;
        uint32_t   n   = adapter_msg_q_pop(adapter->msg_q, &msg);
        if (msg == NULL) {
            // safe quit
            break;
        }
        neu_reqresp_head_t *header = neu_msg_get_header(msg);

        nlog_debug("adapter(%s) recv msg from: %s %p, type: %s, %u",
                   adapter->name, header->sender, header->ctx,
                   neu_reqresp_type_string(header->type), n);
        if (adapter->state == NEU_NODE_RUNNING_STATE_RUNNING) {
            adapter->module->intf_funs->request(
                adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        } else {
            void *ctx = ((neu_reqresp_trans_data_t *) &header[1])->trace_ctx;
            if (neu_otel_data_is_started() && ctx) {
                neu_otel_trace_ctx trace = neu_otel_find_trace(ctx);
                if (trace) {
                    neu_otel_trace_reduce_expected_span_num(trace, 1);
                }
            }
        }

        neu_trans_data_free((neu_reqresp_trans_data_t *) &header[1]);
        neu_msg_free(msg);
    }

    return NULL;
}

static inline zlog_category_t *get_log_category(const char *node)
{
    char name[NEU_NODE_NAME_LEN] = { 0 };
    // replace path separators
    for (int i = 0; node[i]; ++i) {
        name[i] = ('/' == node[i] || '\\' == node[i]) ? '_' : node[i];
    }
    return zlog_get_category(name);
}

neu_adapter_t *neu_adapter_create(neu_adapter_info_t *info, bool load)
{
    int                  rv      = 0;
    int                  init_rv = 0;
    neu_adapter_t *      adapter = NULL;
    neu_event_io_param_t param   = { 0 };

    switch (info->module->type) {
    case NEU_NA_TYPE_DRIVER:
        adapter = (neu_adapter_t *) neu_adapter_driver_create();
        break;
    case NEU_NA_TYPE_APP:
        adapter = calloc(1, sizeof(neu_adapter_t));
        break;
    }

    adapter->control_fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (adapter->control_fd <= 0) {
        free(adapter);
        return NULL;
    }

    adapter->trans_data_fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (adapter->trans_data_fd <= 0) {
        close(adapter->control_fd);
        free(adapter);
        return NULL;
    }

    struct timeval sock_timeout = {
        .tv_sec  = 1,
        .tv_usec = 0,
    };
    if (setsockopt(adapter->control_fd, SOL_SOCKET, SO_SNDTIMEO, &sock_timeout,
                   sizeof(sock_timeout)) < 0 ||
        setsockopt(adapter->control_fd, SOL_SOCKET, SO_RCVTIMEO, &sock_timeout,
                   sizeof(sock_timeout)) < 0 ||
        setsockopt(adapter->trans_data_fd, SOL_SOCKET, SO_SNDTIMEO,
                   &sock_timeout, sizeof(sock_timeout)) < 0 ||
        setsockopt(adapter->trans_data_fd, SOL_SOCKET, SO_RCVTIMEO,
                   &sock_timeout, sizeof(sock_timeout)) < 0) {
        nlog_error("fail to set sock timeout for adapter:%s", info->name);
        close(adapter->trans_data_fd);
        close(adapter->control_fd);
        free(adapter);
        return NULL;
    }

    pthread_mutex_init(&adapter->pending_mtx, NULL);
    utarray_new(adapter->pending_msgs, &adapter_pending_msg_icd);

    adapter->name                    = strdup(info->name);
    adapter->events                  = neu_event_new("adapter");
    adapter->state                   = NEU_NODE_RUNNING_STATE_INIT;
    adapter->handle                  = info->handle;
    adapter->cb_funs.command         = callback_funs.command;
    adapter->cb_funs.response        = callback_funs.response;
    adapter->cb_funs.responseto      = callback_funs.responseto;
    adapter->cb_funs.register_metric = callback_funs.register_metric;
    adapter->cb_funs.update_metric   = callback_funs.update_metric;
    adapter->module                  = info->module;
    adapter->timestamp_lev           = 0;
    adapter->trans_data_port         = 0;
    adapter->log_level               = ZLOG_LEVEL_NOTICE;

    // use port number to distinguish each Linux abstract domain socket
    uint16_t           port  = neu_manager_get_port();
    struct sockaddr_un local = {
        .sun_family = AF_UNIX,
    };
    snprintf(local.sun_path, sizeof(local.sun_path), "%cneuron-%" PRIu16, '\0',
             port);
    rv = bind(adapter->control_fd, (struct sockaddr *) &local,
              sizeof(struct sockaddr_un));
    assert(rv == 0);

    struct sockaddr_un remote = {
        .sun_family = AF_UNIX,
        .sun_path   = "#neuron-manager",
    };
    remote.sun_path[0] = '\0';
    rv = connect(adapter->control_fd, (struct sockaddr *) &remote,
                 sizeof(struct sockaddr_un));
    assert(rv == 0);

    switch (info->module->type) {
    case NEU_NA_TYPE_DRIVER:
        if (adapter->module->display) {
            REGISTER_DRIVER_METRICS(adapter);
        }
        neu_adapter_driver_init((neu_adapter_driver_t *) adapter);
        break;
    case NEU_NA_TYPE_APP: {
        adapter->msg_q = adapter_msg_q_new(adapter->name, 1024);
        pthread_create(&adapter->consumer_tid, NULL, adapter_consumer,
                       (void *) adapter);
        while (true) {
            // use port number to distinguish each Linux abstract domain socket
            port = neu_manager_get_port();
            snprintf(local.sun_path, sizeof(local.sun_path),
                     "%cneuron-%" PRIu16, '\0', port);
            if (bind(adapter->trans_data_fd, (struct sockaddr *) &local,
                     sizeof(struct sockaddr_un)) == 0) {
                adapter->trans_data_port = port;
                break;
            }
        }

        param.usr_data = (void *) adapter;
        param.cb       = adapter_trans_data;
        param.fd       = adapter->trans_data_fd;

        adapter->trans_data_io = neu_event_add_io(adapter->events, param);

        if (adapter->module->display) {
            REGISTER_APP_METRICS(adapter);
        }

        break;
    }
    }

    adapter->plugin = adapter->module->intf_funs->open();
    assert(adapter->plugin != NULL);
    assert(neu_plugin_common_check(adapter->plugin));
    neu_plugin_common_t *common = neu_plugin_to_plugin_common(adapter->plugin);
    common->adapter             = adapter;
    common->adapter_callbacks   = &adapter->cb_funs;
    common->link_state          = NEU_NODE_LINK_STATE_DISCONNECTED;
    common->log                 = get_log_category(adapter->name);
    snprintf(common->name, sizeof(common->name), "%s", adapter->name);

    zlog_level_switch(common->log, default_log_level);

    init_rv = adapter->module->intf_funs->init(adapter->plugin, load);

    if (adapter_load_setting(adapter->name, &adapter->setting) == 0) {
        if (adapter->module->intf_funs->setting(adapter->plugin,
                                                adapter->setting) == 0) {
            adapter->state = NEU_NODE_RUNNING_STATE_READY;
        } else {
            free(adapter->setting);
            adapter->setting = NULL;
        }
    }

    if (info->module->type == NEU_NA_TYPE_DRIVER) {
        adapter_load_group_and_tag((neu_adapter_driver_t *) adapter);
    }

    param.fd       = adapter->control_fd;
    param.usr_data = (void *) adapter;
    param.cb       = adapter_loop;

    adapter->control_io = neu_event_add_io(adapter->events, param);

    adapter_storage_state(adapter->name, adapter->state);

    if (init_rv != 0) {
        nlog_warn("Failed to init adapter: %s", adapter->name);
        neu_adapter_set_error(init_rv);

        if (adapter->module->type == NEU_NA_TYPE_DRIVER) {
            neu_adapter_driver_destroy((neu_adapter_driver_t *) adapter);
        } else {
            neu_event_del_io(adapter->events, adapter->trans_data_io);
        }
        neu_event_del_io(adapter->events, adapter->control_io);

        neu_adapter_destroy(adapter);
        return NULL;
    } else {
        neu_adapter_set_error(0);
        return adapter;
    }
}

uint16_t neu_adapter_trans_data_port(neu_adapter_t *adapter)
{
    return adapter->trans_data_port;
}

int neu_adapter_rename(neu_adapter_t *adapter, const char *new_name)
{
    char *name     = strdup(new_name);
    char *old_name = strdup(adapter->name);
    if (NULL == name) {
        return NEU_ERR_EINTERNAL;
    }

    zlog_category_t *log = get_log_category(name);
    if (NULL == log) {
        free(name);
        free(old_name);
        return NEU_ERR_EINTERNAL;
    }

    if (NEU_NA_TYPE_DRIVER == adapter->module->type) {
        neu_adapter_driver_stop_group_timer((neu_adapter_driver_t *) adapter);
    }

    // fix metrics
    if (adapter->metrics) {
        neu_metrics_del_node(adapter);
    }
    free(adapter->name);
    adapter->name = name;
    if (adapter->metrics) {
        adapter->metrics->name = name;
        neu_metrics_add_node(adapter);
    }

    // fix log
    neu_plugin_common_t *common = neu_plugin_to_plugin_common(adapter->plugin);
    common->log                 = log;
    snprintf(common->name, sizeof(common->name), "%s", adapter->name);
    zlog_level_switch(common->log, default_log_level);

    if (NEU_NA_TYPE_DRIVER == adapter->module->type) {
        neu_adapter_driver_start_group_timer((neu_adapter_driver_t *) adapter);
    }

    remove_logs(old_name);
    free(old_name);

    return 0;
}

void neu_adapter_init(neu_adapter_t *adapter, neu_node_running_state_e state)
{
    neu_req_node_init_t init = { 0 };
    init.state               = state;
    snprintf(init.node, sizeof(init.node), "%s", adapter->name);

    neu_msg_t *msg = neu_msg_new(NEU_REQ_NODE_INIT, NULL, &init);
    if (NULL == msg) {
        nlog_error("failed alloc msg for %s", adapter->name);
        return;
    }
    neu_reqresp_head_t *header = neu_msg_get_header(msg);
    snprintf(header->sender, sizeof(header->sender), "%s", adapter->name);
    snprintf(header->receiver, sizeof(header->receiver), "%s", "manager");

    int ret = neu_send_msg(adapter->control_fd, msg);
    if (0 != ret) {
        nlog_error("%s failed to send init msg to manager, ret: %d, errno: %d",
                   adapter->name, ret, errno);
        neu_msg_free(msg);
    }
}

neu_node_type_e neu_adapter_get_type(neu_adapter_t *adapter)
{
    return adapter->module->type;
}

neu_tag_cache_type_e neu_adapter_get_tag_cache_type(neu_adapter_t *adapter)
{
    return adapter->module->cache_type;
}

static int adapter_register_metric(neu_adapter_t *adapter, const char *name,
                                   const char *help, neu_metric_type_e type,
                                   uint64_t init)
{
    if (NULL == adapter->metrics) {
        adapter->metrics =
            neu_node_metrics_new(adapter, adapter->module->type, adapter->name);
        if (NULL == adapter->metrics) {
            return -1;
        }
        neu_metrics_add_node(adapter);
    }

    if (0 >
        neu_node_metrics_add(adapter->metrics, NULL, name, help, type, init)) {
        return -1;
    }

    return 0;
}

static int adapter_update_metric(neu_adapter_t *adapter,
                                 const char *metric_name, uint64_t n,
                                 const char *group)
{
    if (NULL == adapter->metrics) {
        return -1;
    }

    return neu_node_metrics_update(adapter->metrics, group, metric_name, n);
}

static int adapter_command(neu_adapter_t *adapter, neu_reqresp_head_t header,
                           void *data)
{
    int ret = 0;

    neu_msg_t *msg = neu_msg_new(header.type, header.ctx, data);
    if (NULL == msg) {
        return NEU_ERR_EINTERNAL;
    }
    neu_reqresp_head_t *pheader = neu_msg_get_header(msg);

    snprintf(pheader->sender, sizeof(pheader->sender), "%s", adapter->name);
    switch (pheader->type) {
    case NEU_REQ_DRIVER_DIRECTORY: {
        neu_req_driver_directory_t *cmd = (neu_req_driver_directory_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->driver);
        break;
    }
    case NEU_REQ_FUP_OPEN: {
        neu_req_fup_open_t *cmd = (neu_req_fup_open_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->driver);
        break;
    }
    case NEU_REQ_FUP_DATA: {
        neu_req_fup_data_t *cmd = (neu_req_fup_data_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->driver);
        break;
    }
    case NEU_REQ_FDOWN_OPEN: {
        neu_req_fdown_open_t *cmd = (neu_req_fdown_open_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->driver);
        break;
    }
    case NEU_REQ_FDOWN_DATA: {
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 header.receiver);
        break;
    }
    case NEU_RESP_FDOWN_DATA: {
        neu_resp_fdown_data_t *cmd = (neu_resp_fdown_data_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->driver);
        break;
    }
    case NEU_REQ_DRIVER_ACTION: {
        neu_req_driver_action_t *cmd = (neu_req_driver_action_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->driver);
        break;
    }
    case NEU_REQ_READ_GROUP: {
        neu_req_read_group_t *cmd = (neu_req_read_group_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->driver);
        break;
    }
    case NEU_REQ_READ_GROUP_PAGINATE: {
        neu_req_read_group_paginate_t *cmd =
            (neu_req_read_group_paginate_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->driver);
        break;
    }
    case NEU_REQ_TEST_READ_TAG: {
        neu_req_test_read_tag_t *cmd = (neu_req_test_read_tag_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->driver);
        break;
    }
    case NEU_REQ_WRITE_TAG: {
        neu_req_write_tag_t *cmd = (neu_req_write_tag_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->driver);
        break;
    }
    case NEU_REQ_WRITE_TAGS: {
        neu_req_write_tags_t *cmd = (neu_req_write_tags_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->driver);
        break;
    }
    case NEU_REQ_WRITE_GTAGS: {
        neu_req_write_gtags_t *cmd = (neu_req_write_gtags_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->driver);
        break;
    }
    case NEU_REQ_DEL_NODE: {
        neu_req_del_node_t *cmd = (neu_req_del_node_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s", cmd->node);
        break;
    }
    case NEU_REQ_UPDATE_GROUP:
    case NEU_REQ_GET_GROUP:
    case NEU_REQ_DEL_GROUP:
    case NEU_REQ_ADD_GROUP: {
        neu_req_add_group_t *cmd = (neu_req_add_group_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->driver);
        break;
    }
    case NEU_REQ_GET_TAG:
    case NEU_REQ_UPDATE_TAG:
    case NEU_REQ_DEL_TAG:
    case NEU_REQ_ADD_TAG: {
        neu_req_add_tag_t *cmd = (neu_req_add_tag_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->driver);
        break;
    }
    case NEU_REQ_RENAME_TAG: {
        neu_req_rename_tag_t *cmd = (neu_req_rename_tag_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->driver);
        break;
    }
    case NEU_REQ_IMPORT_TAGS: {
        neu_req_import_tags_t *cmd = (neu_req_import_tags_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s", cmd->node);
        break;
    }
    case NEU_REQ_ADD_GTAG: {
        neu_req_add_gtag_t *cmd = (neu_req_add_gtag_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->driver);
        break;
    }
    case NEU_REQ_UPDATE_NODE:
    case NEU_REQ_NODE_CTL:
    case NEU_REQ_GET_NODE_STATE:
    case NEU_REQ_GET_NODE_SETTING:
    case NEU_REQ_NODE_SETTING: {
        neu_req_node_setting_t *cmd = (neu_req_node_setting_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s", cmd->node);
        break;
    }
    case NEU_REQ_ADD_NODE_PROPERTIES:
    case NEU_REQ_DELETE_NODE_PROPERTIES:
    case NEU_REQ_UPDATE_NODE_PROPERTY:
    case NEU_REQ_GET_NODE_PROPERTIES:
    case NEU_REQ_CHECK_SCHEMA:
    case NEU_REQ_GET_DRIVER_GROUP:
    case NEU_REQ_GET_SUB_DRIVER_TAGS: {
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s", "manager");
        break;
    }
    case NEU_REQRESP_NODE_DELETED: {
        neu_reqresp_node_deleted_t *cmd = (neu_reqresp_node_deleted_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s", cmd->node);
        break;
    }
    case NEU_REQ_UPDATE_LOG_LEVEL: {
        neu_req_update_log_level_t *cmd = (neu_req_update_log_level_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s", cmd->node);
        break;
    }
    case NEU_REQ_PRGFILE_UPLOAD: {
        neu_req_prgfile_upload_t *cmd = (neu_req_prgfile_upload_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->driver);
        break;
    }
    case NEU_REQ_PRGFILE_PROCESS: {
        neu_req_prgfile_process_t *cmd = (neu_req_prgfile_process_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->driver);
        break;
    }
    case NEU_RESP_PRGFILE_PROCESS: {
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 header.sender);
        break;
    }
    case NEU_REQ_SCAN_TAGS: {
        neu_req_scan_tags_t *cmd = (neu_req_scan_tags_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->driver);
        break;
    }
    case NEU_REQ_SERVER_CERT_SELF_SIGN: {
        neu_req_server_cert_self_sign_t *cmd =
            (neu_req_server_cert_self_sign_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->app_name);
        break;
    }
    case NEU_REQ_SERVER_CERT_UPLOAD: {
        neu_req_server_cert_upload_t *cmd =
            (neu_req_server_cert_upload_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->app_name);
        break;
    }
    case NEU_REQ_CLIENT_CERT_DELETE: {
        neu_req_client_cert_del_t *cmd = (neu_req_client_cert_del_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->app_name);
        break;
    }
    case NEU_REQ_CLIENT_CERT_TRUST: {
        neu_req_client_cert_trust_t *cmd = (neu_req_client_cert_trust_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->app_name);
        break;
    }
    case NEU_REQ_SERVER_CERT_INFO: {
        neu_req_server_cert_data_t *cmd = (neu_req_server_cert_data_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->app_name);
        break;
    }
    case NEU_REQ_CLIENT_CERT_INFO: {
        neu_req_client_cert_data_t *cmd = (neu_req_client_cert_data_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->app_name);
        break;
    }
    case NEU_REQ_SERVER_AUTH_SWITCH: {
        neu_req_server_auth_switch_t *cmd =
            (neu_req_server_auth_switch_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->app_name);
        break;
    }
    case NEU_REQ_SERVER_AUTH_SWITCH_STATUS: {
        neu_req_server_auth_switch_status_t *cmd =
            (neu_req_server_auth_switch_status_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->app_name);
        break;
    }
    case NEU_REQ_SERVER_AUTH_USER_ADD: {
        neu_req_server_auth_user_add_t *cmd =
            (neu_req_server_auth_user_add_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->app_name);
        break;
    }
    case NEU_REQ_SERVER_AUTH_USER_DELETE: {
        neu_req_server_auth_user_del_t *cmd =
            (neu_req_server_auth_user_del_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->app_name);
        break;
    }
    case NEU_REQ_SERVER_AUTH_USER_UPDATE_PWD: {
        neu_req_server_auth_user_update_t *cmd =
            (neu_req_server_auth_user_update_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->app_name);
        break;
    }
    case NEU_REQ_SERVER_AUTH_USER_INFO: {
        neu_req_server_auth_users_info_t *cmd =
            (neu_req_server_auth_users_info_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->app_name);
        break;
    }
    case NEU_REQ_SERVER_SECURITY_POLICY: {
        neu_req_server_security_policy_t *cmd =
            (neu_req_server_security_policy_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->app_name);
        break;
    }
    case NEU_REQ_SERVER_SECURITY_POLICY_STATUS: {
        neu_req_server_security_policy_status_t *cmd =
            (neu_req_server_security_policy_status_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->app_name);
        break;
    }
    case NEU_REQ_SERVER_CERT_EXPORT: {
        neu_req_server_cert_export_t *cmd =
            (neu_req_server_cert_export_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->app_name);
        break;
    }
    case NEU_REQ_CLIENT_CERT_UPLOAD: {
        neu_req_client_cert_upload_t *cmd =
            (neu_req_client_cert_upload_t *) data;
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 cmd->app_name);
        break;
    }
    case NEU_RESP_ERROR:
    case NEU_RESP_GET_NODE_PROPERTIES:
    case NEU_RESP_SERVER_AUTH_USER_INFO:
    case NEU_RESP_SERVER_AUTH_SWITCH_STATUS:
    case NEU_RESP_SERVER_SECURITY_POLICY_STATUS:
    case NEU_RESP_SERVER_CERT_EXPORT:
    case NEU_RESP_CLIENT_CERT_INFO:
    case NEU_RESP_SERVER_CERT_INFO: {
        snprintf(pheader->receiver, sizeof(pheader->receiver), "%s",
                 header.sender);
        break;
    }
    default:
        break;
    }

    bool track_pending = adapter_command_expects_reply(header.type);
    if (track_pending) {
        if (!adapter_pending_msg_add(adapter, msg, header.type, header.ctx)) {
            nlog_warn("adapter: %s is uninitializing, reject command %s",
                      adapter->name, neu_reqresp_type_string(header.type));
            neu_msg_free(msg);
            return NEU_ERR_IS_BUSY;
        }
    }

    ret = neu_send_msg(adapter->control_fd, msg);
    if (0 != ret) {
        if (track_pending) {
            adapter_pending_msg_remove(adapter, msg, header.type, header.ctx);
        }
        nlog_error(
            "adapter: %s send %d command %s failed, ret: %d-%d, errno: %s(%d)",
            adapter->name, adapter->control_fd,
            neu_reqresp_type_string(pheader->type), ret, pheader->len,
            strerror(errno), errno);
        neu_msg_free(msg);
        return -1;
    } else {
        return 0;
    }
}

static int adapter_response(neu_adapter_t *adapter, neu_reqresp_head_t *header,
                            void *data)
{
    assert(header->type != NEU_REQRESP_TRANS_DATA);
    neu_msg_exchange(header);

    neu_msg_gen(header, data);
    neu_msg_t *msg = (neu_msg_t *) header;
    int        ret = neu_send_msg(adapter->control_fd, msg);
    if (0 != ret) {
        nlog_error("adapter: %s send response %s failed, ret: %d, errno: %d",
                   adapter->name, neu_reqresp_type_string(header->type), ret,
                   errno);
        neu_msg_free(msg);
    }

    return ret;
}

static int adapter_responseto(neu_adapter_t *     adapter,
                              neu_reqresp_head_t *header, void *data,
                              struct sockaddr_un dst)
{
    assert(header->type == NEU_REQRESP_TRANS_DATA);

    neu_msg_t *msg = neu_msg_new(header->type, header->ctx, data);
    if (NULL == msg) {
        return NEU_ERR_EINTERNAL;
    }
    neu_reqresp_head_t *pheader = neu_msg_get_header(msg);
    snprintf(pheader->sender, sizeof(pheader->sender), "%s", adapter->name);

    int ret = neu_send_msg_to(adapter->control_fd, &dst, msg);
    if (0 != ret) {
        nlog_error("adapter: %s send responseto %s failed, ret: %d, errno: %d",
                   adapter->name, neu_reqresp_type_string(header->type), ret,
                   errno);
        neu_msg_free(msg);
    }

    return ret;
}

static int adapter_trans_data(enum neu_event_io_type type, int fd,
                              void *usr_data)
{
    neu_adapter_t *adapter = (neu_adapter_t *) usr_data;
    if (type != NEU_EVENT_IO_READ) {
        nlog_warn("adapter: %s recv close, exit loop, fd: %d", adapter->name,
                  fd);
        return 0;
    }

    neu_msg_t *msg = NULL;
    int        rv  = neu_recv_msg(adapter->trans_data_fd, &msg);
    if (0 != rv) {
        nlog_warn("adapter: %s recv trans data failed, ret: %d, errno: %s(%d)",
                  adapter->name, rv, strerror(errno), errno);
        return 0;
    }

    neu_reqresp_head_t *header = neu_msg_get_header(msg);

    nlog_debug("adapter(%s) recv msg from: %s %p, type: %s", adapter->name,
               header->sender, header->ctx,
               neu_reqresp_type_string(header->type));

    if (header->type != NEU_REQRESP_TRANS_DATA &&
        header->type != NEU_RESP_ERROR) {
        nlog_warn("adapter: %s recv msg type error, type: %s", adapter->name,
                  neu_reqresp_type_string(header->type));
        neu_msg_free(msg);
        return 0;
    }

    if (header->type == NEU_REQRESP_TRANS_DATA) {
        if (adapter_msg_q_push(adapter->msg_q, msg) < 0) {
            nlog_warn("adapter: %s trans data msg q is full, drop msg",
                      adapter->name);
            neu_trans_data_free((neu_reqresp_trans_data_t *) &header[1]);
            neu_msg_free(msg);
        }
        return 0;
    }

    adapter->module->intf_funs->request(
        adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
    adapter_pending_msg_remove(adapter, msg, header->type, header->ctx);
    neu_msg_free(msg);
    return 0;
}

static int adapter_loop(enum neu_event_io_type type, int fd, void *usr_data)
{
    neu_adapter_t *adapter = (neu_adapter_t *) usr_data;

    if (type != NEU_EVENT_IO_READ) {
        nlog_warn("adapter: %s recv close, exit loop, fd: %d", adapter->name,
                  fd);
        return 0;
    }

    neu_msg_t *msg = NULL;
    int        rv  = neu_recv_msg(adapter->control_fd, &msg);
    if (0 != rv) {
        nlog_warn("adapter: %s recv failed, ret: %d, errno: %s(%d)",
                  adapter->name, rv, strerror(errno), errno);
        return 0;
    }

    neu_reqresp_head_t *header = neu_msg_get_header(msg);

    nlog_info("adapter(%s) recv msg from: %s %p, type: %s", adapter->name,
              header->sender, header->ctx,
              neu_reqresp_type_string(header->type));

    adapter_pending_msg_remove(adapter, msg, header->type, header->ctx);

    switch (header->type) {
    case NEU_REQ_SUBSCRIBE_GROUP: {
        neu_req_subscribe_t *cmd   = (neu_req_subscribe_t *) &header[1];
        neu_resp_error_t     error = { 0 };

        if (adapter->module->type == NEU_NA_TYPE_DRIVER) {
            neu_adapter_driver_subscribe((neu_adapter_driver_t *) adapter, cmd);
        } else {
            adapter->module->intf_funs->request(
                adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
            error.error = NEU_ERR_GROUP_NOT_ALLOW;
        }

        if (error.error == NEU_ERR_SUCCESS && header->monitor) {
            notify_monitor(adapter, NEU_REQ_SUBSCRIBE_GROUP_EVENT, cmd);
        }

        neu_msg_free(msg);
        break;
    }
    case NEU_REQ_UNSUBSCRIBE_GROUP: {
        neu_req_unsubscribe_t *cmd = (neu_req_unsubscribe_t *) &header[1];
        if (adapter->module->type == NEU_NA_TYPE_DRIVER) {
            neu_adapter_driver_unsubscribe((neu_adapter_driver_t *) adapter,
                                           cmd);
        } else {
            adapter->module->intf_funs->request(
                adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        }
        neu_msg_free(msg);
        break;
    }
    case NEU_REQ_UPDATE_SUBSCRIBE_GROUP:
    case NEU_RESP_GET_DRIVER_GROUP:
    case NEU_REQRESP_NODE_DELETED:
    case NEU_REQRESP_NODE_PROPERTIES_CHANGED:
    case NEU_RESP_GET_SUB_DRIVER_TAGS:
    case NEU_REQ_UPDATE_NODE:
    case NEU_RESP_GET_NODE_STATE:
    case NEU_RESP_GET_NODES_STATE:
    case NEU_RESP_GET_NODE_SETTING:
    case NEU_RESP_GET_NODE_PROPERTIES:
    case NEU_REQ_UPDATE_GROUP:
    case NEU_RESP_GET_SUBSCRIBE_GROUP:
    case NEU_RESP_GET_DRIVER_SUBSCRIBE_GROUP:
    case NEU_RESP_GET_DATALAYERS_GROUPS:
    case NEU_RESP_GET_DATALAYERS_TAGS:
    case NEU_RESP_GET_DATALAYERS_TAG:
    case NEU_RESP_ADD_TAG:
    case NEU_RESP_ADD_GTAG:
    case NEU_RESP_IMPORT_TAGS:
    case NEU_RESP_UPDATE_TAG:
    case NEU_RESP_RENAME_TAG:
    case NEU_RESP_GET_TAG:
    case NEU_RESP_GET_NODE:
    case NEU_RESP_GET_PLUGIN:
    case NEU_RESP_GET_GROUP:
    case NEU_RESP_ERROR:
    case NEU_REQRESP_NODES_STATE:
    case NEU_REQ_PRGFILE_PROCESS:
    case NEU_RESP_PRGFILE_PROCESS:
    case NEU_RESP_CHECK_SCHEMA:
    case NEU_RESP_DRIVER_ACTION:
    case NEU_RESP_DRIVER_DIRECTORY:
    case NEU_RESP_FUP_OPEN:
    case NEU_RESP_FDOWN_OPEN:
    case NEU_RESP_FUP_DATA:
    case NEU_REQ_FDOWN_DATA:
    case NEU_REQ_ADD_NODE_EVENT:
    case NEU_REQ_DEL_NODE_EVENT:
    case NEU_REQ_NODE_CTL_EVENT:
    case NEU_REQ_NODE_SETTING_EVENT:
    case NEU_REQ_ADD_GROUP_EVENT:
    case NEU_REQ_DEL_GROUP_EVENT:
    case NEU_REQ_UPDATE_GROUP_EVENT:
    case NEU_REQ_ADD_TAG_EVENT:
    case NEU_REQ_DEL_TAG_EVENT:
    case NEU_REQ_UPDATE_TAG_EVENT:
    case NEU_REQ_RENAME_TAG_EVENT:
    case NEU_REQ_ADD_GTAG_EVENT:
    case NEU_REQ_ADD_PLUGIN_EVENT:
    case NEU_REQ_DEL_PLUGIN_EVENT:
    case NEU_REQ_SUBSCRIBE_GROUP_EVENT:
    case NEU_REQ_UNSUBSCRIBE_GROUP_EVENT:
    case NEU_REQ_UPDATE_SUBSCRIBE_GROUP_EVENT:
    case NEU_REQ_SUBSCRIBE_GROUPS_EVENT:
    case NEU_RESP_WRITE_TAGS:
    case NEU_REQ_SERVER_CERT_INFO:
    case NEU_REQ_CLIENT_CERT_INFO:
    case NEU_REQ_SERVER_CERT_EXPORT:
    case NEU_REQ_SERVER_AUTH_SWITCH_STATUS:
    case NEU_REQ_SERVER_SECURITY_POLICY_STATUS:
    case NEU_REQ_SERVER_AUTH_USER_INFO:
    case NEU_RESP_SERVER_CERT_INFO:
    case NEU_RESP_SERVER_CERT_EXPORT:
    case NEU_RESP_SERVER_AUTH_SWITCH_STATUS:
        adapter->module->intf_funs->request(
            adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        neu_msg_free(msg);
        break;
    case NEU_RESP_SERVER_AUTH_USER_INFO: {
        adapter->module->intf_funs->request(
            adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        neu_resp_server_auth_users_info_fini(
            (neu_resp_server_auth_users_info_t *) &header[1]);
        neu_msg_free(msg);
        break;
    }
    case NEU_RESP_CLIENT_CERT_INFO: {
        adapter->module->intf_funs->request(
            adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        neu_resp_client_certs_data_free(
            (neu_resp_client_certs_data_t *) &header[1]);
        neu_msg_free(msg);
        break;
    }
    case NEU_RESP_SERVER_SECURITY_POLICY_STATUS: {
        adapter->module->intf_funs->request(
            adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        neu_resp_server_security_policy_status_fini(
            (neu_resp_server_security_policy_status_t *) &header[1]);
        neu_msg_free(msg);
        break;
    }
    case NEU_REQ_SERVER_CERT_SELF_SIGN:
    case NEU_REQ_SERVER_AUTH_SWITCH: {
        int error_no = adapter->module->intf_funs->request(
            adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        neu_resp_error_t error = { 0 };
        error.error            = error_no;
        header->type           = NEU_RESP_ERROR;
        neu_msg_exchange(header);
        reply(adapter, header, &error);
        break;
    }
    case NEU_REQ_SERVER_CERT_UPLOAD: {
        int error_no = adapter->module->intf_funs->request(
            adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        neu_req_server_cert_upload_fini(
            (neu_req_server_cert_upload_t *) &header[1]);
        neu_resp_error_t error = { 0 };
        error.error            = error_no;
        header->type           = NEU_RESP_ERROR;
        neu_msg_exchange(header);
        reply(adapter, header, &error);
        break;
    }
    case NEU_REQ_CLIENT_CERT_DELETE: {
        int error_no = adapter->module->intf_funs->request(
            adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        neu_req_client_cert_del_fini((neu_req_client_cert_del_t *) &header[1]);
        neu_resp_error_t error = { 0 };
        error.error            = error_no;
        header->type           = NEU_RESP_ERROR;
        neu_msg_exchange(header);
        reply(adapter, header, &error);
        break;
    }
    case NEU_REQ_CLIENT_CERT_TRUST: {
        int error_no = adapter->module->intf_funs->request(
            adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        neu_req_client_cert_del_fini(
            (neu_req_client_cert_trust_t *) &header[1]);
        neu_resp_error_t error = { 0 };
        error.error            = error_no;
        header->type           = NEU_RESP_ERROR;
        neu_msg_exchange(header);
        reply(adapter, header, &error);
        break;
    }
    case NEU_REQ_CLIENT_CERT_UPLOAD: {
        int error_no = adapter->module->intf_funs->request(
            adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        neu_req_client_cert_upload_fini(
            (neu_req_client_cert_upload_t *) &header[1]);
        neu_resp_error_t error = { 0 };
        error.error            = error_no;
        header->type           = NEU_RESP_ERROR;
        neu_msg_exchange(header);
        reply(adapter, header, &error);
        break;
    }
    case NEU_REQ_SERVER_AUTH_USER_ADD: {
        int error_no = adapter->module->intf_funs->request(
            adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        neu_req_server_auth_user_add_fini(
            (neu_req_server_auth_user_add_t *) &header[1]);
        neu_resp_error_t error = { 0 };
        error.error            = error_no;
        header->type           = NEU_RESP_ERROR;
        neu_msg_exchange(header);
        reply(adapter, header, &error);
        break;
    }
    case NEU_REQ_SERVER_AUTH_USER_UPDATE_PWD: {
        int error_no = adapter->module->intf_funs->request(
            adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        neu_req_server_auth_user_update_fini(
            (neu_req_server_auth_user_update_t *) &header[1]);
        neu_resp_error_t error = { 0 };
        error.error            = error_no;
        header->type           = NEU_RESP_ERROR;
        neu_msg_exchange(header);
        reply(adapter, header, &error);
        break;
    }
    case NEU_REQ_SERVER_SECURITY_POLICY: {
        int error_no = adapter->module->intf_funs->request(
            adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        neu_resp_server_security_policy_status_fini(
            (neu_req_server_security_policy_t *) &header[1]);
        neu_resp_error_t error = { 0 };
        error.error            = error_no;
        header->type           = NEU_RESP_ERROR;
        neu_msg_exchange(header);
        reply(adapter, header, &error);
        break;
    }
    case NEU_REQ_SERVER_AUTH_USER_DELETE: {
        int error_no = adapter->module->intf_funs->request(
            adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        neu_req_server_auth_user_del_fini(
            (neu_req_server_auth_user_del_t *) &header[1]);
        neu_resp_error_t error = { 0 };
        error.error            = error_no;
        header->type           = NEU_RESP_ERROR;
        neu_msg_exchange(header);
        reply(adapter, header, &error);
        break;
    }
    case NEU_RESP_READ_GROUP:
        adapter->module->intf_funs->request(
            adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        neu_resp_read_free((neu_resp_read_group_t *) &header[1]);
        neu_msg_free(msg);
        break;
    case NEU_REQ_READ_GROUP: {
        neu_resp_error_t error = { 0 };

        if (adapter->module->type == NEU_NA_TYPE_DRIVER) {
            neu_adapter_driver_read_group((neu_adapter_driver_t *) adapter,
                                          header);
        } else {
            neu_req_read_group_fini((neu_req_read_group_t *) &header[1]);
            error.error  = NEU_ERR_GROUP_NOT_ALLOW;
            header->type = NEU_RESP_ERROR;
            neu_msg_exchange(header);
            reply(adapter, header, &error);
        }

        break;
    }
    case NEU_RESP_READ_GROUP_PAGINATE:
        adapter->module->intf_funs->request(
            adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        neu_resp_read_paginate_free(
            (neu_resp_read_group_paginate_t *) &header[1]);
        neu_msg_free(msg);
        break;
    case NEU_REQ_READ_GROUP_PAGINATE: {
        neu_resp_error_t error = { 0 };

        if (adapter->module->type == NEU_NA_TYPE_DRIVER) {
            neu_adapter_driver_read_group_paginate(
                (neu_adapter_driver_t *) adapter, header);
        } else {
            neu_req_read_group_paginate_fini(
                (neu_req_read_group_paginate_t *) &header[1]);
            error.error  = NEU_ERR_GROUP_NOT_ALLOW;
            header->type = NEU_RESP_ERROR;
            neu_msg_exchange(header);
            reply(adapter, header, &error);
        }

        break;
    }
    case NEU_REQ_WRITE_TAG: {
        neu_resp_error_t error = { 0 };

        neu_otel_trace_ctx trace = NULL;
        neu_otel_scope_ctx scope = NULL;
        if (neu_otel_control_is_started()) {
            trace = neu_otel_find_trace(header->ctx);
            if (trace) {
                scope = neu_otel_add_span(trace);
                neu_otel_scope_set_span_name(scope, "adapter write tag");
                char new_span_id[36] = { 0 };
                neu_otel_new_span_id(new_span_id);
                neu_otel_scope_set_span_id(scope, new_span_id);
                uint8_t *p_sp_id = neu_otel_scope_get_pre_span_id(scope);
                if (p_sp_id) {
                    neu_otel_scope_set_parent_span_id2(scope, p_sp_id, 8);
                }
                neu_otel_scope_add_span_attr_int(scope, "thread id",
                                                 (int64_t) pthread_self());
                neu_otel_scope_set_span_start_time(scope, neu_time_ns());
            }
        }

        bool re_flag = false;

        if (adapter->module->type == NEU_NA_TYPE_DRIVER) {
            int w_error = neu_adapter_driver_write_tag(
                (neu_adapter_driver_t *) adapter, header);
            if (NEU_ERR_SUCCESS == w_error) {
                re_flag = true;
            } else {
                if (neu_otel_control_is_started() && trace) {
                    if (w_error != NEU_ERR_SUCCESS) {
                        neu_otel_scope_set_status_code2(
                            scope, NEU_OTEL_STATUS_ERROR, w_error);
                    } else {
                        neu_otel_scope_set_status_code2(
                            scope, NEU_OTEL_STATUS_OK, w_error);
                    }
                }
            }
        } else {
            neu_req_write_tag_value_fini((neu_req_write_tag_t *) &header[1]);
            neu_req_write_tag_fini((neu_req_write_tag_t *) &header[1]);
            error.error  = NEU_ERR_GROUP_NOT_ALLOW;
            header->type = NEU_RESP_ERROR;
            neu_msg_exchange(header);
            reply(adapter, header, &error);
            if (neu_otel_control_is_started() && trace) {
                neu_otel_scope_set_status_code2(scope, NEU_OTEL_STATUS_ERROR,
                                                NEU_ERR_GROUP_NOT_ALLOW);
            }
        }

        if (neu_otel_control_is_started() && trace) {
            neu_otel_scope_set_span_end_time(scope, neu_time_ns());
            if (!re_flag) {
                neu_otel_trace_set_final(trace);
            }
        }

        break;
    }
    case NEU_REQ_WRITE_TAGS: {
        neu_resp_error_t error = { 0 };

        neu_otel_trace_ctx trace = NULL;
        neu_otel_scope_ctx scope = NULL;
        if (neu_otel_control_is_started()) {
            trace = neu_otel_find_trace(header->ctx);
            if (trace) {
                scope = neu_otel_add_span(trace);
                neu_otel_scope_set_span_name(scope, "adapter write tags");
                char new_span_id[36] = { 0 };
                neu_otel_new_span_id(new_span_id);
                neu_otel_scope_set_span_id(scope, new_span_id);
                uint8_t *p_sp_id = neu_otel_scope_get_pre_span_id(scope);
                if (p_sp_id) {
                    neu_otel_scope_set_parent_span_id2(scope, p_sp_id, 8);
                }
                neu_otel_scope_add_span_attr_int(scope, "thread id",
                                                 (int64_t) pthread_self());
                neu_otel_scope_set_span_start_time(scope, neu_time_ns());
            }
        }

        bool re_flag = false;

        if (adapter->module->type != NEU_NA_TYPE_DRIVER) {
            neu_req_write_tags_value_fini((neu_req_write_tags_t *) &header[1]);
            neu_req_write_tags_fini((neu_req_write_tags_t *) &header[1]);
            error.error  = NEU_ERR_GROUP_NOT_ALLOW;
            header->type = NEU_RESP_ERROR;
            neu_msg_exchange(header);
            reply(adapter, header, &error);
            if (neu_otel_control_is_started() && trace) {
                neu_otel_scope_set_status_code2(scope, NEU_OTEL_STATUS_ERROR,
                                                NEU_ERR_GROUP_NOT_ALLOW);
            }
        } else {
            int w_error = neu_adapter_driver_write_tags(
                (neu_adapter_driver_t *) adapter, header);

            if (NEU_ERR_SUCCESS == w_error) {
                re_flag = true;
            } else {
                if (neu_otel_control_is_started() && trace) {
                    if (neu_otel_control_is_started() && trace) {
                        if (w_error != NEU_ERR_SUCCESS) {
                            neu_otel_scope_set_status_code2(
                                scope, NEU_OTEL_STATUS_ERROR, w_error);
                        } else {
                            neu_otel_scope_set_status_code2(
                                scope, NEU_OTEL_STATUS_OK, w_error);
                        }
                    }
                }
            }
        }

        if (neu_otel_control_is_started() && trace) {
            neu_otel_scope_set_span_end_time(scope, neu_time_ns());
            if (!re_flag) {
                neu_otel_trace_set_final(trace);
            }
        }

        break;
    }
    case NEU_REQ_WRITE_GTAGS: {
        neu_resp_error_t error = { 0 };

        neu_otel_trace_ctx trace = NULL;
        neu_otel_scope_ctx scope = NULL;
        if (neu_otel_control_is_started()) {
            trace = neu_otel_find_trace(header->ctx);
            if (trace) {
                scope = neu_otel_add_span(trace);
                neu_otel_scope_set_span_name(scope, "adapter write tags");
                char new_span_id[36] = { 0 };
                neu_otel_new_span_id(new_span_id);
                neu_otel_scope_set_span_id(scope, new_span_id);
                uint8_t *p_sp_id = neu_otel_scope_get_pre_span_id(scope);
                if (p_sp_id) {
                    neu_otel_scope_set_parent_span_id2(scope, p_sp_id, 8);
                }
                neu_otel_scope_add_span_attr_int(scope, "thread id",
                                                 (int64_t) pthread_self());
                neu_otel_scope_set_span_start_time(scope, neu_time_ns());
            }
        }

        bool re_flag = false;

        if (adapter->module->type != NEU_NA_TYPE_DRIVER) {
            neu_req_write_gtags_value_fini(
                (neu_req_write_gtags_t *) &header[1]);
            neu_req_write_gtags_fini((neu_req_write_gtags_t *) &header[1]);
            error.error  = NEU_ERR_GROUP_NOT_ALLOW;
            header->type = NEU_RESP_ERROR;
            neu_msg_exchange(header);
            reply(adapter, header, &error);

            if (neu_otel_control_is_started() && trace) {
                neu_otel_scope_set_status_code2(scope, NEU_OTEL_STATUS_ERROR,
                                                NEU_ERR_GROUP_NOT_ALLOW);
            }
        } else {
            int w_error = neu_adapter_driver_write_gtags(
                (neu_adapter_driver_t *) adapter, header);

            if (NEU_ERR_SUCCESS == w_error) {
                re_flag = true;
            } else {
                if (neu_otel_control_is_started() && trace) {
                    if (neu_otel_control_is_started() && trace) {
                        if (w_error != NEU_ERR_SUCCESS) {
                            neu_otel_scope_set_status_code2(
                                scope, NEU_OTEL_STATUS_ERROR, w_error);
                        } else {
                            neu_otel_scope_set_status_code2(
                                scope, NEU_OTEL_STATUS_OK, w_error);
                        }
                    }
                }
            }
        }

        if (neu_otel_control_is_started() && trace) {
            neu_otel_scope_set_span_end_time(scope, neu_time_ns());
            if (!re_flag) {
                neu_otel_trace_set_final(trace);
            }
        }
        break;
    }
    case NEU_REQ_NODE_SETTING: {
        neu_req_node_setting_t *cmd   = (neu_req_node_setting_t *) &header[1];
        neu_resp_error_t        error = { 0 };
        nlog_notice("setting node:%s", cmd->node);
        error.error = neu_adapter_set_setting(adapter, cmd->setting);
        if (error.error == NEU_ERR_SUCCESS) {
            adapter_storage_setting(adapter->name, cmd->setting);
            // ownership of `cmd->setting` transfer
            if (header->monitor) {
                notify_monitor(adapter, NEU_REQ_NODE_SETTING_EVENT, cmd);
            } else {
                free(cmd->setting);
            }
        } else {
            free(cmd->setting);
        }

        header->type = NEU_RESP_ERROR;
        neu_msg_exchange(header);
        reply(adapter, header, &error);
        break;
    }
    case NEU_REQ_GET_NODE_SETTING: {
        neu_resp_get_node_setting_t resp  = { 0 };
        neu_resp_error_t            error = { 0 };

        neu_msg_exchange(header);
        error.error = neu_adapter_get_setting(adapter, &resp.setting);
        if (error.error != NEU_ERR_SUCCESS) {
            header->type = NEU_RESP_ERROR;
            reply(adapter, header, &error);
        } else {
            header->type = NEU_RESP_GET_NODE_SETTING;
            snprintf(resp.node, sizeof(resp.node), "%s", adapter->name);
            reply(adapter, header, &resp);
        }
        break;
    }
    case NEU_REQ_GET_NODE_STATE: {
        neu_resp_get_node_state_t *resp =
            (neu_resp_get_node_state_t *) &header[1];

        if (NULL != adapter->metrics) {
            pthread_mutex_lock(&adapter->metrics->lock);
            neu_metric_entry_t *e = NULL;
            HASH_FIND_STR(adapter->metrics->entries, NEU_METRIC_LAST_RTT_MS, e);
            resp->rtt = NULL != e ? e->value : 0;
            pthread_mutex_unlock(&adapter->metrics->lock);
        }
        resp->state  = neu_adapter_get_state(adapter);
        header->type = NEU_RESP_GET_NODE_STATE;
        neu_msg_exchange(header);
        reply(adapter, header, resp);
        break;
    }
    case NEU_REQ_GET_GROUP: {

        neu_req_get_group_t *cmd = (neu_req_get_group_t *) &header[1];

        neu_msg_exchange(header);

        if (adapter->module->type == NEU_NA_TYPE_DRIVER) {
            neu_resp_get_group_t resp = {
                .groups = neu_adapter_driver_get_group(
                    (neu_adapter_driver_t *) adapter, cmd->q_group)
            };
            header->type = NEU_RESP_GET_GROUP;
            reply(adapter, header, &resp);
        } else {
            neu_resp_error_t error = { .error = NEU_ERR_GROUP_NOT_ALLOW };

            header->type = NEU_RESP_ERROR;
            reply(adapter, header, &error);
        }
        break;
    }
    case NEU_REQ_GET_TAG: {
        neu_req_get_tag_t *cmd   = (neu_req_get_tag_t *) &header[1];
        neu_resp_error_t   error = { .error = 0 };
        UT_array *         tags  = NULL;

        if (adapter->module->type == NEU_NA_TYPE_DRIVER) {
            error.error = neu_adapter_driver_query_tag(
                (neu_adapter_driver_t *) adapter, cmd->group, cmd->name, &tags);
        } else {
            error.error = NEU_ERR_GROUP_NOT_ALLOW;
        }

        neu_msg_exchange(header);
        if (error.error != NEU_ERR_SUCCESS) {
            header->type = NEU_RESP_ERROR;
            reply(adapter, header, &error);
        } else {
            neu_resp_get_tag_t resp = { .tags = tags };

            header->type = NEU_RESP_GET_TAG;
            reply(adapter, header, &resp);
        }

        break;
    }
    case NEU_REQ_ADD_GROUP: {
        neu_req_add_group_t *cmd   = (neu_req_add_group_t *) &header[1];
        neu_resp_error_t     error = { 0 };
        nlog_notice("add group node:%s group:%s interval:%d", cmd->driver,
                    cmd->group, cmd->interval);
        if (cmd->interval < NEU_GROUP_INTERVAL_LIMIT) {
            error.error = NEU_ERR_GROUP_PARAMETER_INVALID;
        } else {
            if (adapter->module->type == NEU_NA_TYPE_DRIVER) {
                error.error = neu_adapter_driver_add_group(
                    (neu_adapter_driver_t *) adapter, cmd->group, cmd->interval,
                    NULL);
            } else {
                error.error = NEU_ERR_GROUP_NOT_ALLOW;
            }
        }

        if (error.error == NEU_ERR_SUCCESS) {
            adapter_storage_add_group(adapter->name, cmd->group, cmd->interval,
                                      NULL);
            if (header->monitor) {
                notify_monitor(adapter, NEU_REQ_ADD_GROUP_EVENT, cmd);
            }
        }

        neu_msg_exchange(header);
        header->type = NEU_RESP_ERROR;
        reply(adapter, header, &error);
        break;
    }
    case NEU_REQ_UPDATE_DRIVER_GROUP: {
        neu_req_update_group_t *cmd  = (neu_req_update_group_t *) &header[1];
        neu_resp_update_group_t resp = { 0 };
        nlog_notice("update group node:%s old_name:%s new_name:%s interval:%d",
                    header->receiver, cmd->group, cmd->new_name, cmd->interval);
        if (adapter->module->type == NEU_NA_TYPE_DRIVER) {
            resp.error = neu_adapter_driver_update_group(
                (neu_adapter_driver_t *) adapter, cmd->group, cmd->new_name,
                cmd->interval);
        } else {
            resp.error = NEU_ERR_GROUP_NOT_ALLOW;
        }

        if (resp.error == NEU_ERR_SUCCESS) {
            adapter_storage_update_group(adapter->name, cmd->group,
                                         cmd->new_name, cmd->interval);
            if (header->monitor) {
                notify_monitor(adapter, NEU_REQ_UPDATE_GROUP_EVENT, cmd);
            }
        }

        snprintf(resp.driver, sizeof(resp.driver), "%s", cmd->driver);
        snprintf(resp.group, sizeof(resp.group), "%s", cmd->group);
        snprintf(resp.new_name, sizeof(resp.new_name), "%s", cmd->new_name);
        header->type = NEU_RESP_UPDATE_DRIVER_GROUP;
        neu_msg_exchange(header);
        reply(adapter, header, &resp);
        break;
    }
    case NEU_REQ_DEL_GROUP: {
        neu_req_del_group_t *cmd   = (neu_req_del_group_t *) &header[1];
        neu_resp_error_t     error = { 0 };
        nlog_notice("del group node:%s group:%s", cmd->driver, cmd->group);
        if (adapter->module->type == NEU_NA_TYPE_DRIVER) {
            error.error = neu_adapter_driver_del_group(
                (neu_adapter_driver_t *) adapter, cmd->group);
        } else {
            adapter->module->intf_funs->request(
                adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
            neu_msg_free(msg);
            break;
        }

        if (error.error == NEU_ERR_SUCCESS) {
            adapter_storage_del_group(cmd->driver, cmd->group);
            if (header->monitor) {
                notify_monitor(adapter, NEU_REQ_DEL_GROUP_EVENT, cmd);
            }
        }

        neu_msg_exchange(header);
        header->type = NEU_RESP_ERROR;
        reply(adapter, header, &error);
        break;
    }
    case NEU_REQ_NODE_CTL: {
        neu_req_node_ctl_t *cmd   = (neu_req_node_ctl_t *) &header[1];
        neu_resp_error_t    error = { 0 };

        switch (cmd->ctl) {
        case NEU_ADAPTER_CTL_START:
            error.error = neu_adapter_start(adapter);
            break;
        case NEU_ADAPTER_CTL_STOP:
            error.error = neu_adapter_stop(adapter);
            break;
        }

        if (0 == error.error && header->monitor) {
            notify_monitor(adapter, NEU_REQ_NODE_CTL_EVENT, cmd);
        }

        neu_msg_exchange(header);
        header->type = NEU_RESP_ERROR;
        reply(adapter, header, &error);
        break;
    }
    case NEU_REQ_NODE_RENAME: {
        neu_req_node_rename_t *cmd  = (neu_req_node_rename_t *) &header[1];
        neu_resp_node_rename_t resp = { 0 };
        resp.error = neu_adapter_rename(adapter, cmd->new_name);
        snprintf(header->receiver, sizeof(header->receiver), "%s",
                 header->sender);
        snprintf(header->sender, sizeof(header->sender), "%s", cmd->new_name);
        snprintf(resp.node, sizeof(resp.node), "%s", cmd->node);
        snprintf(resp.new_name, sizeof(resp.new_name), "%s", cmd->new_name);
        header->type = NEU_RESP_NODE_RENAME;
        reply(adapter, header, &resp);
        break;
    }
    case NEU_REQ_DEL_TAG: {
        neu_req_del_tag_t *cmd   = (neu_req_del_tag_t *) &header[1];
        neu_resp_error_t   error = { 0 };

        if (adapter->module->type == NEU_NA_TYPE_DRIVER) {
            for (int i = 0; i < cmd->n_tag; i++) {
                nlog_notice("del tag node:%s group:%s tag:%s", cmd->driver,
                            cmd->group, cmd->tags[i]);
                int ret = neu_adapter_driver_del_tag(
                    (neu_adapter_driver_t *) adapter, cmd->group, cmd->tags[i]);
                if (0 == ret) {
                    adapter_storage_del_tag(cmd->driver, cmd->group,
                                            cmd->tags[i]);
                } else {
                    error.error = ret;
                    break;
                }
            }
        } else {
            error.error = adapter->module->intf_funs->request(
                adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
            neu_req_del_tag_fini((neu_req_del_tag_t *) &header[1]);
            neu_msg_free(msg);
            break;
        }

        if (0 == error.error && header->monitor) {
            notify_monitor(adapter, NEU_REQ_DEL_TAG_EVENT, cmd);
        } else {
            for (uint16_t i = 0; i < cmd->n_tag; i++) {
                free(cmd->tags[i]);
            }
            free(cmd->tags);
        }

        neu_msg_exchange(header);
        header->type = NEU_RESP_ERROR;
        reply(adapter, header, &error);
        break;
    }
    case NEU_REQ_ADD_TAG: {
        neu_req_add_tag_t *cmd  = (neu_req_add_tag_t *) &header[1];
        neu_resp_add_tag_t resp = { 0 };

        if (adapter->module->type == NEU_NA_TYPE_DRIVER) {
            for (int i = 0; i < cmd->n_tag; i++) {
                for (int k = 0; k < i; k++) {
                    if (strcmp(cmd->tags[i].name, cmd->tags[k].name) == 0) {
                        neu_resp_add_tag_result(&resp, i,
                                                NEU_ERR_TAG_NAME_CONFLICT);
                    }
                }
                int ret = neu_adapter_driver_validate_tag(
                    (neu_adapter_driver_t *) adapter, cmd->group,
                    &cmd->tags[i]);
                if (ret != 0) {
                    neu_resp_add_tag_result(&resp, i, ret);
                }
                ret = neu_adapter_driver_check_tag(
                    (neu_adapter_driver_t *) adapter, cmd->group,
                    &cmd->tags[i]);
                if (ret != 0) {
                    neu_resp_add_tag_result(&resp, i, ret);
                }
            }
        } else {
            resp.error = NEU_ERR_GROUP_NOT_ALLOW;
            neu_resp_add_tag_result(&resp, 0, NEU_ERR_GROUP_NOT_ALLOW);
        }

        if (resp.error != 0 || resp.results != NULL || resp.index != 0) {
            for (uint16_t i = 0; i < cmd->n_tag; i++) {
                neu_tag_fini(&cmd->tags[i]);
            }
            neu_msg_exchange(header);
            header->type = NEU_RESP_ADD_TAG;
            free(cmd->tags);
            dedup_add_tag_results_by_index(&resp);
            reply(adapter, header, &resp);
            break;
        }

        int ret =
            neu_adapter_driver_try_add_tag((neu_adapter_driver_t *) adapter,
                                           cmd->group, cmd->tags, cmd->n_tag);
        if (ret != 0) {
            resp.error = ret;
        }
        if (resp.error != 0 || resp.results != NULL || resp.index != 0) {
            for (uint16_t i = 0; i < cmd->n_tag; i++) {
                neu_tag_fini(&cmd->tags[i]);
            }
            neu_msg_exchange(header);
            header->type = NEU_RESP_ADD_TAG;
            free(cmd->tags);
            dedup_add_tag_results_by_index(&resp);
            reply(adapter, header, &resp);
            break;
        }

        for (int i = 0; i < cmd->n_tag; i++) {
            neu_adapter_driver_add_tag((neu_adapter_driver_t *) adapter,
                                       cmd->group, &cmd->tags[i],
                                       NEU_DEFAULT_GROUP_INTERVAL);
        }

        adapter_storage_add_tags(cmd->driver, cmd->group, cmd->tags,
                                 cmd->n_tag);
        if (header->monitor) {
            notify_monitor(adapter, NEU_REQ_ADD_TAG_EVENT, cmd);
        } else {
            neu_req_add_tag_fini(cmd);
        }

        neu_msg_exchange(header);
        header->type = NEU_RESP_ADD_TAG;
        dedup_add_tag_results_by_index(&resp);
        reply(adapter, header, &resp);
        break;
    }
    case NEU_REQ_ADD_GTAG: {
        neu_req_add_gtag_t *cmd   = (neu_req_add_gtag_t *) &header[1];
        neu_resp_add_tag_t  resp  = { 0 };
        int                 error = -1;

        if (adapter->module->type != NEU_NA_TYPE_DRIVER) {
            resp.error = NEU_ERR_GROUP_NOT_ALLOW;
        } else {
            if (neu_adapter_validate_gtags(adapter, cmd, &resp) == 0 &&
                neu_adapter_try_add_gtags(adapter, cmd, &resp) == 0 &&
                neu_adapter_add_gtags(adapter, cmd, &resp) == 0) {
                for (int i = 0; i < cmd->n_group; i++) {
                    adapter_storage_add_tags(cmd->driver, cmd->groups[i].group,
                                             cmd->groups[i].tags,
                                             cmd->groups[i].n_tag);
                }
                if (header->monitor) {
                    notify_monitor(adapter, NEU_REQ_ADD_GTAG_EVENT, cmd);
                    error = 0;
                }
            }
        }

        if (error != 0) {
            for (int i = 0; i < cmd->n_group; i++) {
                for (int j = 0; j < cmd->groups[i].n_tag; j++) {
                    neu_tag_fini(&cmd->groups[i].tags[j]);
                }
                free(cmd->groups[i].tags);
            }
            free(cmd->groups);
        }

        neu_msg_exchange(header);
        header->type = NEU_RESP_ADD_GTAG;
        reply(adapter, header, &resp);
        break;
    }
    case NEU_REQ_IMPORT_TAGS: {
        neu_req_import_tags_t *cmd  = (neu_req_import_tags_t *) &header[1];
        neu_resp_add_tag_t     resp = { 0 };

        if (adapter->module->type != NEU_NA_TYPE_DRIVER) {
            resp.error = NEU_ERR_GROUP_NOT_ALLOW;
        } else {
            const char *plugin_name = adapter->module->module_name;
            if (!neu_plugin_support_import_tags(adapter, plugin_name)) {
                resp.error = NEU_ERR_PLUGIN_NOT_SUPPORT_IMPORT_TAGS;
            } else {
                char json_file_path[512] = { 0 };
                if (neu_adapter_get_json_path_for_plugin(
                        adapter, plugin_name, json_file_path,
                        sizeof(json_file_path)) != 0) {
                    resp.error = NEU_ERR_LIBRARY_NOT_FOUND;
                } else {
                    neu_req_add_gtag_t gtag_cmd = { 0 };
                    snprintf(gtag_cmd.driver, sizeof(gtag_cmd.driver), "%s",
                             cmd->node);

                    if (neu_adapter_parse_json_to_gtags(json_file_path,
                                                        &gtag_cmd) == 0) {
                        if (neu_adapter_validate_gtags(adapter, &gtag_cmd,
                                                       &resp) == 0 &&
                            neu_adapter_try_add_gtags(adapter, &gtag_cmd,
                                                      &resp) == 0 &&
                            neu_adapter_add_gtags(adapter, &gtag_cmd, &resp) ==
                                0) {

                            for (int i = 0; i < gtag_cmd.n_group; i++) {
                                adapter_storage_add_tags(
                                    gtag_cmd.driver, gtag_cmd.groups[i].group,
                                    gtag_cmd.groups[i].tags,
                                    gtag_cmd.groups[i].n_tag);
                            }
                        }

                        for (int i = 0; i < gtag_cmd.n_group; i++) {
                            for (int j = 0; j < gtag_cmd.groups[i].n_tag; j++) {
                                neu_tag_fini(&gtag_cmd.groups[i].tags[j]);
                            }
                            free(gtag_cmd.groups[i].tags);
                        }
                        free(gtag_cmd.groups);
                    } else {
                        resp.error = NEU_ERR_FILE_READ_FAILURE;
                    }
                }
            }
        }

        neu_msg_exchange(header);
        header->type = NEU_RESP_IMPORT_TAGS;
        reply(adapter, header, &resp);
        break;
    }
    case NEU_REQ_UPDATE_TAG: {
        neu_req_update_tag_t *cmd  = (neu_req_update_tag_t *) &header[1];
        neu_resp_update_tag_t resp = { 0 };
        uint16_t              updated_count = 0;

        if (adapter->module->type == NEU_NA_TYPE_DRIVER) {

            for (int i = 0; i < cmd->n_tag; i++) {
                int ret = neu_adapter_driver_validate_tag(
                    (neu_adapter_driver_t *) adapter, cmd->group,
                    &cmd->tags[i]);
                if (ret == 0) {
                    ret = neu_adapter_driver_update_tag(
                        (neu_adapter_driver_t *) adapter, cmd->group,
                        &cmd->tags[i]);
                    if (ret == 0) {
                        adapter_storage_update_tag(cmd->driver, cmd->group,
                                                   &cmd->tags[i]);

                        updated_count += 1;
                    } else {
                        resp.error = ret;
                        neu_resp_add_tag_result(&resp, i, ret);
                        break;
                    }
                } else {
                    resp.error = ret;
                    neu_resp_add_tag_result(&resp, i, ret);
                    break;
                }
            }
        } else {
            resp.error = NEU_ERR_GROUP_NOT_ALLOW;
            neu_resp_add_tag_result(&resp, 0, NEU_ERR_GROUP_NOT_ALLOW);
        }

        resp.index = updated_count;

        for (uint16_t i = resp.index; i < cmd->n_tag; i++) {
            neu_tag_fini(&cmd->tags[i]);
        }
        if (resp.index > 0) {
            cmd->n_tag = resp.index;
            if (header->monitor) {
                notify_monitor(adapter, NEU_REQ_UPDATE_TAG_EVENT, cmd);
            } else {
                neu_req_add_tag_fini(cmd);
            }
        } else {
            free(cmd->tags);
        }

        neu_msg_exchange(header);
        header->type = NEU_RESP_UPDATE_TAG;
        reply(adapter, header, &resp);
        break;
    }
    case NEU_REQ_RENAME_TAG: {
        neu_req_rename_tag_t *cmd  = (neu_req_rename_tag_t *) &header[1];
        neu_resp_rename_tag_t resp = { 0 };

        if (adapter->module->type == NEU_NA_TYPE_DRIVER) {
            resp.error = neu_adapter_driver_rename_tag(
                (neu_adapter_driver_t *) adapter, cmd->group, cmd->old_name,
                cmd->new_name);
            if (resp.error == 0) {
                rv = adapter_storage_rename_tag(cmd->driver, cmd->group,
                                                cmd->old_name, cmd->new_name);
                if (rv != 0) {
                    // rollback in-memory rename on persistence failure
                    nlog_error("persist rename failed, rolling back "
                               "tag:%s->%s node:%s grp:%s",
                               cmd->old_name, cmd->new_name, cmd->driver,
                               cmd->group);
                    neu_adapter_driver_rename_tag(
                        (neu_adapter_driver_t *) adapter, cmd->group,
                        cmd->new_name, cmd->old_name);
                    resp.error = NEU_ERR_EINTERNAL;
                } else if (header->monitor) {
                    notify_monitor(adapter, NEU_REQ_RENAME_TAG_EVENT, cmd);
                }
            }
        } else {
            resp.error = NEU_ERR_GROUP_NOT_ALLOW;
        }

        neu_msg_exchange(header);
        header->type = NEU_RESP_RENAME_TAG;
        reply(adapter, header, &resp);
        break;
    }
    case NEU_REQ_NODE_UNINIT: {
        neu_req_node_uninit_t *cmd = (neu_req_node_uninit_t *) &header[1];
        char                   name[NEU_NODE_NAME_LEN]     = { 0 };
        char                   receiver[NEU_NODE_NAME_LEN] = { 0 };

        if (!adapter_begin_uninit(adapter)) {
            /* A duplicate uninit request while draining. Reply with an error
             * instead of leaving its sender waiting forever. */
            adapter_reply_uninit_duplicate(adapter, msg);
            break;
        }

        adapter_wait_pending_before_uninit(adapter);
        neu_adapter_uninit(adapter);

        header->type = NEU_RESP_NODE_UNINIT;
        neu_msg_exchange(header);
        snprintf(header->sender, sizeof(header->sender), "%s", adapter->name);
        snprintf(cmd->node, sizeof(cmd->node), "%s", adapter->name);

        neu_msg_gen(header, cmd);

        snprintf(name, sizeof(name), "%s", adapter->name);
        snprintf(receiver, sizeof(receiver), "%s", header->receiver);

        int ret = neu_send_msg(adapter->control_fd, msg);
        if (0 != ret) {
            nlog_error("%s %d send uninit msg to %s error: %s(%d)", name,
                       adapter->control_fd, receiver, strerror(errno), errno);
            neu_msg_free(msg);
        } else {
            nlog_notice("%s send uninit msg to %s succeeded", name, receiver);
        }
        break;
    }
    case NEU_REQ_UPDATE_LOG_LEVEL: {
        neu_req_update_log_level_t *cmd =
            (neu_req_update_log_level_t *) &header[1];
        neu_resp_error_t error = { 0 };
        adapter->log_level     = cmd->log_level;
        zlog_level_switch(neu_plugin_to_plugin_common(adapter->plugin)->log,
                          cmd->log_level);

        struct timeval tv = { 0 };
        gettimeofday(&tv, NULL);
        adapter->timestamp_lev = tv.tv_sec;

        neu_msg_exchange(header);
        header->type = NEU_RESP_ERROR;
        reply(adapter, header, &error);

        break;
    }
    case NEU_REQ_UPDATE_NODE_LOG_LEVEL: {
        neu_req_update_node_log_level_t *cmd =
            (neu_req_update_node_log_level_t *) &header[1];

        adapter->log_level = cmd->log_level;
        zlog_level_switch(neu_plugin_to_plugin_common(adapter->plugin)->log,
                          cmd->log_level);

        struct timeval tv = { 0 };
        gettimeofday(&tv, NULL);
        adapter->timestamp_lev = tv.tv_sec;

        nlog_debug("Node %s log level updated to %d",
                   neu_plugin_to_plugin_common(adapter->plugin)->name,
                   cmd->log_level);

        neu_msg_free((neu_msg_t *) header);
        break;
    }
    case NEU_REQ_PRGFILE_UPLOAD: {
        adapter->module->intf_funs->request(
            adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        break;
    }
    case NEU_REQ_SCAN_TAGS: {
        neu_adapter_driver_scan_tags((neu_adapter_driver_t *) adapter, header);
        break;
    }
    case NEU_RESP_SCAN_TAGS: {
        adapter->module->intf_funs->request(
            adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        neu_msg_free(msg);
        break;
    }
    case NEU_REQ_TEST_READ_TAG: {
        neu_adapter_driver_test_read_tag((neu_adapter_driver_t *) adapter,
                                         header);
        break;
    }
    case NEU_RESP_TEST_READ_TAG: {
        adapter->module->intf_funs->request(
            adapter->plugin, (neu_reqresp_head_t *) header, &header[1]);
        neu_msg_free(msg);
        break;
    }
    case NEU_REQ_DRIVER_ACTION: {
        neu_resp_driver_action_t error = { 0 };
        neu_req_driver_action_t *cmd   = (neu_req_driver_action_t *) &header[1];

        neu_adapter_driver_cmd((neu_adapter_driver_t *) adapter,
                               (const char *) cmd->action);
        neu_msg_exchange(header);
        header->type = NEU_RESP_DRIVER_ACTION;
        reply(adapter, header, &error);

        free(cmd->action);
        break;
    }
    case NEU_REQ_DRIVER_DIRECTORY: {
        neu_req_driver_directory_t *cmd =
            (neu_req_driver_directory_t *) &header[1];

        neu_adapter_driver_directory((neu_adapter_driver_t *) adapter,
                                     (neu_reqresp_head_t *) header, cmd);
        break;
    }
    case NEU_REQ_FUP_OPEN: {
        neu_req_fup_open_t *cmd = (neu_req_fup_open_t *) &header[1];

        neu_adapter_driver_fup_open((neu_adapter_driver_t *) adapter,
                                    (neu_reqresp_head_t *) header, cmd->path);
        break;
    }
    case NEU_REQ_FDOWN_OPEN: {
        neu_req_fdown_open_t *cmd = (neu_req_fdown_open_t *) &header[1];

        neu_adapter_driver_fdown_open(
            (neu_adapter_driver_t *) adapter, (neu_reqresp_head_t *) header,
            header->sender, cmd->src_path, cmd->dst_path, cmd->size);
        break;
    }
    case NEU_RESP_FDOWN_DATA: {
        neu_resp_fdown_data_t *cmd = (neu_resp_fdown_data_t *) &header[1];
        neu_adapter_driver_fdown_data((neu_adapter_driver_t *) adapter,
                                      (neu_reqresp_head_t *) header, cmd->data,
                                      cmd->len, cmd->more);
        free(cmd->data);
        neu_msg_free(msg);
        break;
    }
    case NEU_REQ_FUP_DATA: {
        neu_req_fup_data_t *cmd = (neu_req_fup_data_t *) &header[1];

        neu_adapter_driver_fup_data((neu_adapter_driver_t *) adapter,
                                    (neu_reqresp_head_t *) header, cmd->path);
        break;
    }
    default:
        nlog_warn("adapter: %s recv msg type error, type: %s", adapter->name,
                  neu_reqresp_type_string(header->type));
        assert(false);
        break;
    }

    return 0;
}

int neu_adapter_validate_gtags(neu_adapter_t *adapter, neu_req_add_gtag_t *cmd,
                               neu_resp_add_tag_t *resp)
{
    neu_adapter_driver_t *driver_adapter = (neu_adapter_driver_t *) adapter;
    if (neu_adapter_driver_new_group_count(driver_adapter, cmd) +
            neu_adapter_driver_group_count(driver_adapter) >
        NEU_GROUP_MAX_PER_NODE) {
        resp->error = NEU_ERR_GROUP_MAX_GROUPS;
        resp->index = 0;
        return NEU_ERR_GROUP_MAX_GROUPS;
    }

    for (int group_index = 0; group_index < cmd->n_group; group_index++) {
        neu_gdatatag_t *current_group = &cmd->groups[group_index];
        for (int tag_index = 0; tag_index < current_group->n_tag; tag_index++) {
            int validation_result = neu_adapter_driver_validate_tag(
                driver_adapter, current_group->group,
                &current_group->tags[tag_index]);
            if (validation_result != 0) {
                resp->error = validation_result;
                resp->index = 0;
                return validation_result;
            }
            resp->index += 1;
        }
    }

    return 0;
}

int neu_adapter_try_add_gtags(neu_adapter_t *adapter, neu_req_add_gtag_t *cmd,
                              neu_resp_add_tag_t *resp)
{
    for (int group_index = 0; group_index < cmd->n_group; group_index++) {
        int add_result = neu_adapter_driver_try_add_tag(
            (neu_adapter_driver_t *) adapter, cmd->groups[group_index].group,
            cmd->groups[group_index].tags, cmd->groups[group_index].n_tag);
        if (add_result != 0) {
            for (int added_groups_count = 0; added_groups_count < group_index;
                 added_groups_count++) {
                neu_adapter_driver_try_del_tag(
                    (neu_adapter_driver_t *) adapter,
                    cmd->groups[added_groups_count].n_tag);
            }
            resp->index = 0;
            resp->error = add_result;
            return add_result;
        }
    }
    return 0;
}

int neu_adapter_add_gtags(neu_adapter_t *adapter, neu_req_add_gtag_t *cmd,
                          neu_resp_add_tag_t *resp)
{
    for (int group_index = 0; group_index < cmd->n_group; group_index++) {
        // ensure group created`
        neu_adapter_driver_add_group((neu_adapter_driver_t *) adapter,
                                     cmd->groups[group_index].group,
                                     cmd->groups[group_index].interval,
                                     cmd->groups[group_index].context);
        adapter_storage_add_group(adapter->name, cmd->groups[group_index].group,
                                  cmd->groups[group_index].interval,
                                  cmd->groups[group_index].context);
        for (int tag_index = 0; tag_index < cmd->groups[group_index].n_tag;
             tag_index++) {
            int add_tag_result = neu_adapter_driver_add_tag(
                (neu_adapter_driver_t *) adapter,
                cmd->groups[group_index].group,
                &cmd->groups[group_index].tags[tag_index],
                cmd->groups[group_index].interval);

            if (add_tag_result != 0) {
                for (int added_group_index = 0; added_group_index < group_index;
                     added_group_index++) {
                    for (int added_tag_index = 0;
                         added_tag_index < cmd->groups[added_group_index].n_tag;
                         added_tag_index++) {
                        neu_adapter_driver_del_tag(
                            (neu_adapter_driver_t *) adapter,
                            cmd->groups[added_group_index].group,
                            cmd->groups[added_group_index]
                                .tags[added_tag_index]
                                .name);
                    }
                }
                for (int added_tag_index = 0; added_tag_index < tag_index;
                     added_tag_index++) {
                    neu_adapter_driver_del_tag(
                        (neu_adapter_driver_t *) adapter,
                        cmd->groups[group_index].group,
                        cmd->groups[group_index].tags[added_tag_index].name);
                }

                neu_adapter_driver_try_del_tag((neu_adapter_driver_t *) adapter,
                                               cmd->groups[group_index].n_tag -
                                                   tag_index);

                for (++group_index; group_index < cmd->n_group; group_index++) {
                    neu_adapter_driver_try_del_tag(
                        (neu_adapter_driver_t *) adapter,
                        cmd->groups[group_index].n_tag);
                }

                resp->index = 0;
                resp->error = add_tag_result;
                return add_tag_result;
            }
        }
    }
    return 0;
}

static void adapter_del_io(neu_adapter_t *adapter, neu_event_io_t **io)
{
    if (adapter->events != NULL && *io != NULL) {
        neu_event_del_io(adapter->events, *io);
        *io = NULL;
    }
}

static void adapter_stop_consumer(neu_adapter_t *adapter)
{
    if (adapter->msg_q != NULL) {
        adapter_msg_q_exit(adapter->msg_q);
    }

    if (adapter->consumer_tid != 0) {
        pthread_join(adapter->consumer_tid, NULL);
        adapter->consumer_tid = 0;
    }
}

static void adapter_close_event_thread(neu_adapter_t *adapter)
{
    if (adapter->events == NULL) {
        return;
    }

    // This also joins the adapter event thread. It must be called from a
    // thread other than the adapter event thread and before plugin close.
    neu_event_close(adapter->events);

    adapter->events        = NULL;
    adapter->control_io    = NULL;
    adapter->trans_data_io = NULL;
    adapter->timer_lev     = NULL;
    adapter->timer_connect = NULL;
}

void neu_adapter_destroy(neu_adapter_t *adapter)
{
    nlog_notice("adapter %s destroy", adapter->name);

    // Normally the consumer was already stopped in neu_adapter_uninit();
    // keep this idempotent for teardown/error paths.
    adapter_stop_consumer(adapter);

    // Stop all remaining core-to-plugin callback sources before releasing
    // the plugin. neu_event_close() joins the adapter event thread; deleting
    // individual IO or timers is not a callback convergence barrier.
    adapter_close_event_thread(adapter);

    if (adapter->module->type == NEU_NA_TYPE_DRIVER) {
        // Idempotent; normally driver uninit already stopped this event loop.
        neu_adapter_driver_destroy((neu_adapter_driver_t *) adapter);
    }

    // All adapter callback threads are now stopped. No core callback can
    // enter the plugin after this point.
    if (adapter->plugin != NULL) {
        adapter->module->intf_funs->close(adapter->plugin);
        adapter->plugin = NULL;
    }

    close(adapter->control_fd);
    close(adapter->trans_data_fd);
    adapter->control_fd    = -1;
    adapter->trans_data_fd = -1;

    if (NULL != adapter->metrics) {
        neu_metrics_del_node(adapter);
        neu_node_metrics_free(adapter->metrics);
        adapter->metrics = NULL;
    }

    if (adapter->msg_q != NULL) {
        adapter_msg_q_free(adapter->msg_q);
        adapter->msg_q = NULL;
    }

    if (adapter->pending_msgs != NULL) {
        if (utarray_len(adapter->pending_msgs) != 0) {
            nlog_warn("adapter: %s destroy with %u pending msgs", adapter->name,
                      utarray_len(adapter->pending_msgs));
        }
        utarray_free(adapter->pending_msgs);
        adapter->pending_msgs = NULL;
    }
    pthread_mutex_destroy(&adapter->pending_mtx);

    char *setting = NULL;
    if (adapter_load_setting(adapter->name, &setting) != 0) {
        remove_logs(adapter->name);
    } else {
        free(setting);
    }

    if (adapter->name != NULL) {
        free(adapter->name);
    }
    if (NULL != adapter->setting) {
        free(adapter->setting);
    }

#ifdef NEU_RELEASE
    if (adapter->handle != NULL) {
        dlclose(adapter->handle);
    }
#endif
    free(adapter);
}

int neu_adapter_uninit(neu_adapter_t *adapter)
{
    adapter_begin_uninit(adapter);
    adapter_stop_consumer(adapter);

    if (adapter->module->type == NEU_NA_TYPE_DRIVER) {
        neu_adapter_driver_uninit((neu_adapter_driver_t *) adapter);

        if (adapter->timer_connect != NULL) {
            neu_event_del_timer(adapter->events, adapter->timer_connect);
            adapter->timer_connect = NULL;
        }

        // Stop the driver event loop before plugin uninit so no timer callback
        // can enter the plugin during teardown. The cache is released later.
        neu_adapter_driver_close_events((neu_adapter_driver_t *) adapter);
    }

    adapter->module->intf_funs->uninit(adapter->plugin);

    adapter_del_io(adapter, &adapter->trans_data_io);
    adapter_del_io(adapter, &adapter->control_io);

    if (adapter->module->type == NEU_NA_TYPE_DRIVER) {
        neu_adapter_driver_destroy((neu_adapter_driver_t *) adapter);
    }

    nlog_notice("Stop the adapter(%s)", adapter->name);
    return 0;
}

int neu_adapter_start(neu_adapter_t *adapter)
{
    const neu_plugin_intf_funs_t *intf_funs = adapter->module->intf_funs;
    neu_err_code_e                error     = NEU_ERR_SUCCESS;

    switch (adapter->state) {
    case NEU_NODE_RUNNING_STATE_INIT:
        error = NEU_ERR_NODE_NOT_READY;
        break;
    case NEU_NODE_RUNNING_STATE_RUNNING:
        error = NEU_ERR_NODE_IS_RUNNING;
        break;
    case NEU_NODE_RUNNING_STATE_READY:
    case NEU_NODE_RUNNING_STATE_STOPPED:
        break;
    }

    if (error != NEU_ERR_SUCCESS) {
        return error;
    }

    error = intf_funs->start(adapter->plugin);
    if (error == NEU_ERR_SUCCESS) {
        adapter->state = NEU_NODE_RUNNING_STATE_RUNNING;
        adapter_storage_state(adapter->name, adapter->state);
        if (NEU_NA_TYPE_DRIVER == neu_adapter_get_type(adapter)) {
            neu_adapter_driver_start_group_timer(
                (neu_adapter_driver_t *) adapter);
        }

        if (adapter->module->type == NEU_NA_TYPE_DRIVER) {
            neu_event_timer_param_t param = {
                .second      = 5,
                .millisecond = 0,
                .usr_data    = (void *) adapter,
                .type        = NEU_EVENT_TIMER_BLOCK,
            };

            param.cb = neu_adapter_driver_try_connect;
            adapter->timer_connect =
                neu_event_add_timer(adapter->events, param);
        }
    }

    return error;
}

int neu_adapter_start_single(neu_adapter_t *adapter)
{
    const neu_plugin_intf_funs_t *intf_funs = adapter->module->intf_funs;

    adapter->state = NEU_NODE_RUNNING_STATE_RUNNING;
    return intf_funs->start(adapter->plugin);
}

int neu_adapter_stop(neu_adapter_t *adapter)
{
    const neu_plugin_intf_funs_t *intf_funs = adapter->module->intf_funs;
    neu_err_code_e                error     = NEU_ERR_SUCCESS;

    switch (adapter->state) {
    case NEU_NODE_RUNNING_STATE_INIT:
    case NEU_NODE_RUNNING_STATE_READY:
        error = NEU_ERR_NODE_NOT_RUNNING;
        break;
    case NEU_NODE_RUNNING_STATE_STOPPED:
        error = NEU_ERR_NODE_IS_STOPED;
        break;
    case NEU_NODE_RUNNING_STATE_RUNNING:
        break;
    }

    if (error != NEU_ERR_SUCCESS) {
        return error;
    }

    error = intf_funs->stop(adapter->plugin);
    if (error == NEU_ERR_SUCCESS) {
        adapter->state = NEU_NODE_RUNNING_STATE_STOPPED;
        adapter_storage_state(adapter->name, adapter->state);
        if (NEU_NA_TYPE_DRIVER == neu_adapter_get_type(adapter)) {
            neu_adapter_driver_stop_group_timer(
                (neu_adapter_driver_t *) adapter);
        }
        neu_adapter_reset_metrics(adapter);

        if (adapter->timer_connect != NULL) {
            neu_event_del_timer(adapter->events, adapter->timer_connect);
            adapter->timer_connect = NULL;
        }
    }

    return error;
}

int neu_adapter_set_setting(neu_adapter_t *adapter, const char *setting)
{
    int rv = -1;

    const neu_plugin_intf_funs_t *intf_funs;

    intf_funs = adapter->module->intf_funs;
    rv        = intf_funs->setting(adapter->plugin, setting);
    if (rv == 0) {
        if (adapter->setting != NULL) {
            free(adapter->setting);
        }
        adapter->setting = strdup(setting);

        if (adapter->state == NEU_NODE_RUNNING_STATE_INIT) {
            adapter->state = NEU_NODE_RUNNING_STATE_READY;
            neu_adapter_start(adapter);
        }
    } else {
        rv = NEU_ERR_NODE_SETTING_INVALID;
    }

    return rv;
}

int neu_adapter_set_setting_stopped(neu_adapter_t *adapter, const char *setting)
{
    const neu_plugin_intf_funs_t *intf_funs = adapter->module->intf_funs;
    int   rv   = intf_funs->setting(adapter->plugin, setting);
    char *copy = NULL;

    if (rv != 0) {
        return NEU_ERR_NODE_SETTING_INVALID;
    }

    // Legacy MQTT opens the broker inside setting(). Close it before the
    // copied node is left for the operator to start.
    rv = intf_funs->stop(adapter->plugin);
    if (rv != 0) {
        return rv;
    }

    copy = strdup(setting);
    if (NULL == copy) {
        return NEU_ERR_EINTERNAL;
    }
    if (adapter->setting != NULL) {
        free(adapter->setting);
    }
    adapter->setting = copy;
    adapter->state   = NEU_NODE_RUNNING_STATE_STOPPED;
    return NEU_ERR_SUCCESS;
}

int neu_adapter_get_setting(neu_adapter_t *adapter, char **config)
{
    if (adapter->setting != NULL) {
        *config = strdup(adapter->setting);
        return NEU_ERR_SUCCESS;
    }

    return NEU_ERR_NODE_SETTING_NOT_FOUND;
}

neu_node_state_t neu_adapter_get_state(neu_adapter_t *adapter)
{
    neu_node_state_t     state  = { 0 };
    neu_plugin_common_t *common = neu_plugin_to_plugin_common(adapter->plugin);

    state.link      = common->link_state;
    state.running   = adapter->state;
    state.log_level = adapter->log_level;

    return state;
}

UT_array *neu_adapter_get_groups(neu_adapter_t *adapter, const char *filter)
{
    if (adapter->module->type != NEU_NA_TYPE_DRIVER) {
        return NULL;
    } else {
        return neu_adapter_driver_get_group((neu_adapter_driver_t *) adapter,
                                            filter);
    }
}

neu_event_timer_t *neu_adapter_add_timer(neu_adapter_t *         adapter,
                                         neu_event_timer_param_t param)
{
    return neu_event_add_timer(adapter->events, param);
}

void neu_adapter_del_timer(neu_adapter_t *adapter, neu_event_timer_t *timer)
{
    neu_event_del_timer(adapter->events, timer);
}

int neu_adapter_register_group_metric(neu_adapter_t *adapter,
                                      const char *group_name, const char *name,
                                      const char *help, neu_metric_type_e type,
                                      uint64_t init)
{
    if (NULL == adapter->metrics) {
        return -1;
    }

    return neu_node_metrics_add(adapter->metrics, group_name, name, help, type,
                                init);
}

int neu_adapter_update_group_metric(neu_adapter_t *adapter,
                                    const char *   group_name,
                                    const char *metric_name, uint64_t n)
{
    if (NULL == adapter->metrics) {
        return -1;
    }

    return neu_node_metrics_update(adapter->metrics, group_name, metric_name,
                                   n);
}

int neu_adapter_metric_update_group_name(neu_adapter_t *adapter,
                                         const char *   group_name,
                                         const char *   new_group_name)
{
    if (NULL == adapter->metrics) {
        return -1;
    }

    return neu_node_metrics_update_group(adapter->metrics, group_name,
                                         new_group_name);
}

void neu_adapter_del_group_metrics(neu_adapter_t *adapter,
                                   const char *   group_name)
{
    if (NULL != adapter->metrics) {
        neu_node_metrics_del_group(adapter->metrics, group_name);
    }
}

inline static void reply(neu_adapter_t *adapter, neu_reqresp_head_t *header,
                         void *data)
{
    neu_msg_gen(header, data);
    int ret = neu_send_msg(adapter->control_fd, (neu_msg_t *) header);
    if (0 != ret) {
        nlog_warn("%s reply %s to %s, error: %s(%d)", header->sender,
                  neu_reqresp_type_string(header->type), header->receiver,
                  strerror(errno), errno);
    }
}

inline static void notify_monitor(neu_adapter_t *    adapter,
                                  neu_reqresp_type_e event, void *data)
{
    neu_msg_t *msg = neu_msg_new(event, NULL, data);
    if (NULL == msg) {
        return;
    }
    neu_reqresp_head_t *header = neu_msg_get_header(msg);
    snprintf(header->receiver, sizeof(header->receiver), "%s", "monitor");
    strncpy(header->sender, adapter->name, NEU_NODE_NAME_LEN);
    int ret = neu_send_msg(adapter->control_fd, msg);
    if (0 != ret) {
        nlog_warn("notify %s of %s, error: %s(%d)", header->receiver,
                  neu_reqresp_type_string(header->type), strerror(errno),
                  errno);
        neu_msg_free(msg);
    }
}

static const struct {
    const char *plugin_name;
    const char *json_file_path;
} plugin_json_mapping[] = {
    { "Fanuc Focas Ethernet", "plugins/tags/focas_cnc.json" },
    { "focas", "plugins/tags/focas_cnc.json" },

    { "HEIDENHAIN CNC", "plugins/tags/heidenhain_cnc.json" },
    { "heidenhain_cnc", "plugins/tags/heidenhain_cnc.json" },

    { "KND CNC", "plugins/tags/knd_cnc.json" },
    { "knd", "plugins/tags/knd_cnc.json" },

    { "Brother CNC", "plugins/tags/brother_cnc.json" },
    { "brother", "plugins/tags/brother_cnc.json" },

    { "Mazak CNC", "plugins/tags/mazak_cnc.json" },
    { "mazak", "plugins/tags/mazak_cnc.json" },
    { "GSK CNC", "plugins/tags/gsk_cnc.json" },
    { "gsk", "plugins/tags/gsk_cnc.json" },

    // neuhub SYNTEC CNC
    // neuhub MITSUBISHI CNC

    { NULL, NULL }
};

int neu_adapter_get_json_path_for_plugin(neu_adapter_t *adapter,
                                         const char *   plugin_name,
                                         char *json_file_path, size_t path_size)
{
    if (!plugin_name || !json_file_path) {
        return -1;
    }

    if (strcmp(plugin_name, "neuhub") == 0 ||
        strcmp(plugin_name, "Neuron HUB") == 0) {
        if (adapter && adapter->setting) {
            json_t *setting_json = json_loads(adapter->setting, 0, NULL);
            if (setting_json) {
                json_t *params_obj = json_object_get(setting_json, "params");
                if (params_obj) {
                    json_t *type_obj = json_object_get(params_obj, "type");
                    if (json_is_integer(type_obj)) {
                        int type_value = json_integer_value(type_obj);
                        if (type_value == 2) {
                            snprintf(json_file_path, path_size,
                                     "plugins/tags/syntec_cnc.json");
                            json_decref(setting_json);
                            return 0;
                        } else if (type_value == 3) {
                            snprintf(json_file_path, path_size,
                                     "plugins/tags/mitsubishi_cnc.json");
                            json_decref(setting_json);
                            return 0;
                        }
                    }
                }
                json_decref(setting_json);
            }
        }
        return -1;
    }

    for (int i = 0; plugin_json_mapping[i].plugin_name != NULL; i++) {
        if (strcmp(plugin_json_mapping[i].plugin_name, plugin_name) == 0) {
            strncpy(json_file_path, plugin_json_mapping[i].json_file_path,
                    path_size - 1);
            json_file_path[path_size - 1] = '\0';
            return 0;
        }
    }

    char safe_plugin_name[256];
    strncpy(safe_plugin_name, plugin_name, sizeof(safe_plugin_name) - 1);
    safe_plugin_name[sizeof(safe_plugin_name) - 1] = '\0';

    for (char *p = safe_plugin_name; *p; p++) {
        if (*p == ' ') {
            *p = '_';
        }
    }

    snprintf(json_file_path, path_size, "plugins/tags/%s.json",
             safe_plugin_name);
    return 0;
}

bool neu_plugin_support_import_tags(neu_adapter_t *adapter,
                                    const char *   plugin_name)
{
    if (!plugin_name) {
        return false;
    }

    if (strcmp(plugin_name, "neuhub") == 0 ||
        strcmp(plugin_name, "Neuron HUB") == 0) {
        if (adapter && adapter->setting) {
            json_t *setting_json = json_loads(adapter->setting, 0, NULL);
            if (setting_json) {
                json_t *params_obj = json_object_get(setting_json, "params");
                if (params_obj) {
                    json_t *type_obj = json_object_get(params_obj, "type");
                    if (json_is_integer(type_obj)) {
                        int type_value = json_integer_value(type_obj);
                        json_decref(setting_json);
                        return (type_value == 2 ||
                                type_value ==
                                    3); // SYNTEC CNC(2) MITSUBISHI CNC(3)
                    }
                }
                json_decref(setting_json);
            }
        }
        return false;
    }

    for (int i = 0; plugin_json_mapping[i].plugin_name != NULL; i++) {
        if (strcmp(plugin_json_mapping[i].plugin_name, plugin_name) == 0) {
            return true;
        }
    }

    return false;
}

bool neu_plugin_support_import_tags_simple(const char *plugin_name)
{
    if (!plugin_name) {
        return false;
    }

    if (strcmp(plugin_name, "neuhub") == 0 ||
        strcmp(plugin_name, "Neuron HUB") == 0) {
        return true;
    }

    for (int i = 0; plugin_json_mapping[i].plugin_name != NULL; i++) {
        if (strcmp(plugin_json_mapping[i].plugin_name, plugin_name) == 0) {
            return true;
        }
    }

    return false;
}

int neu_adapter_parse_json_to_gtags(const char *        json_file_path,
                                    neu_req_add_gtag_t *gtag_cmd)
{
    FILE *       fp   = NULL;
    json_t *     root = NULL;
    json_error_t error;
    int          ret = -1;

    if (!json_file_path || !gtag_cmd) {
        return -1;
    }

    fp = fopen(json_file_path, "r");
    if (!fp) {
        nlog_error("Failed to open JSON file: %s", json_file_path);
        return -1;
    }

    root = json_loadf(fp, 0, &error);
    fclose(fp);

    if (!root) {
        nlog_error("Failed to parse JSON file %s: %s", json_file_path,
                   error.text);
        return -1;
    }

    json_t *groups_array = json_object_get(root, "groups");
    if (!json_is_array(groups_array)) {
        nlog_error("JSON file %s does not contain valid 'groups' array",
                   json_file_path);
        goto cleanup;
    }

    size_t group_count = json_array_size(groups_array);
    if (group_count == 0) {
        nlog_warn("JSON file %s contains empty groups array", json_file_path);
        ret = 0;
        goto cleanup;
    }

    gtag_cmd->n_group = group_count;
    gtag_cmd->groups  = calloc(group_count, sizeof(neu_gdatatag_t));
    if (!gtag_cmd->groups) {
        nlog_error("Failed to allocate memory for groups");
        goto cleanup;
    }

    for (size_t i = 0; i < group_count; i++) {
        json_t *group_obj = json_array_get(groups_array, i);
        if (!json_is_object(group_obj)) {
            nlog_error("Group %zu is not a valid object", i);
            goto cleanup;
        }

        json_t *group_name = json_object_get(group_obj, "group");
        if (!json_is_string(group_name)) {
            nlog_error("Group %zu missing valid 'group' name", i);
            goto cleanup;
        }
        strncpy(gtag_cmd->groups[i].group, json_string_value(group_name),
                NEU_GROUP_NAME_LEN - 1);

        json_t *interval = json_object_get(group_obj, "interval");
        gtag_cmd->groups[i].interval =
            json_is_integer(interval) ? json_integer_value(interval) : 1000;

        json_t *tags_array = json_object_get(group_obj, "tags");
        if (!json_is_array(tags_array)) {
            nlog_error("Group %zu does not contain valid 'tags' array", i);
            goto cleanup;
        }

        size_t tag_count          = json_array_size(tags_array);
        gtag_cmd->groups[i].n_tag = tag_count;

        if (tag_count > 0) {
            gtag_cmd->groups[i].tags = calloc(tag_count, sizeof(neu_datatag_t));
            if (!gtag_cmd->groups[i].tags) {
                nlog_error("Failed to allocate memory for tags in group %zu",
                           i);
                goto cleanup;
            }

            for (size_t j = 0; j < tag_count; j++) {
                json_t *tag_obj = json_array_get(tags_array, j);
                if (!json_is_object(tag_obj)) {
                    nlog_error("Tag %zu in group %zu is not a valid object", j,
                               i);
                    goto cleanup;
                }

                json_t *name        = json_object_get(tag_obj, "name");
                json_t *address     = json_object_get(tag_obj, "address");
                json_t *type        = json_object_get(tag_obj, "type");
                json_t *attribute   = json_object_get(tag_obj, "attribute");
                json_t *description = json_object_get(tag_obj, "description");

                if (!json_is_string(name) || !json_is_string(address) ||
                    !json_is_integer(type)) {
                    nlog_error("Tag %zu in group %zu missing required fields",
                               j, i);
                    goto cleanup;
                }

                gtag_cmd->groups[i].tags[j].name =
                    strdup(json_string_value(name));
                gtag_cmd->groups[i].tags[j].address =
                    strdup(json_string_value(address));
                gtag_cmd->groups[i].tags[j].type = json_integer_value(type);
                gtag_cmd->groups[i].tags[j].attribute =
                    json_is_integer(attribute) ? json_integer_value(attribute)
                                               : NEU_ATTRIBUTE_READ;
                gtag_cmd->groups[i].tags[j].description =
                    json_is_string(description)
                    ? strdup(json_string_value(description))
                    : strdup("");

                json_t *precision = json_object_get(tag_obj, "precision");
                json_t *decimal   = json_object_get(tag_obj, "decimal");
                json_t *bias      = json_object_get(tag_obj, "bias");

                gtag_cmd->groups[i].tags[j].precision =
                    json_is_integer(precision) ? json_integer_value(precision)
                                               : 0;
                gtag_cmd->groups[i].tags[j].decimal =
                    json_is_number(decimal) ? json_number_value(decimal) : 0.0;
                gtag_cmd->groups[i].tags[j].bias =
                    json_is_number(bias) ? json_number_value(bias) : 0.0;
            }
        }
    }

    ret = 0;

cleanup:
    if (root) {
        json_decref(root);
    }

    if (ret != 0 && gtag_cmd->groups) {
        for (int i = 0; i < gtag_cmd->n_group; i++) {
            if (gtag_cmd->groups[i].tags) {
                for (int j = 0; j < gtag_cmd->groups[i].n_tag; j++) {
                    neu_tag_fini(&gtag_cmd->groups[i].tags[j]);
                }
                free(gtag_cmd->groups[i].tags);
            }
        }
        free(gtag_cmd->groups);
        gtag_cmd->groups  = NULL;
        gtag_cmd->n_group = 0;
    }

    return ret;
}