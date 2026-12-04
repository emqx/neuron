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

#include <stdlib.h>
#include <string.h>

#include <jansson.h>

#include "adapter.h"
#include "adapter/adapter_internal.h"
#include "define.h"
#include "errcodes.h"
#include "mqtt_v2/mqtt_v2_params.h"
#include "plugin.h"
#include "utils/log.h"
#include "json/neu_json_error.h"
#include "json/neu_json_fn.h"

#include "adapter_handle.h"
#include "handle.h"
#include "parser/neu_json_global_config.h"
#include "parser/neu_json_node.h"
#include "utils/http.h"
#include "utils/set.h"
#include "utils/utextend.h"
#include "utils/uthash.h"

static int tags_length(const char *tags)
{
    int   length = 0;
    char *tag    = NULL;
    char *tmp    = strdup(tags);
    char *save   = NULL;

    tag = strtok_r(tmp, ",", &save);
    while (tag != NULL) {
        length++;
        tag = strtok_r(NULL, ",", &save);
    }

    free(tmp);
    return length;
}

/*
'!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '-', '+', '=', '[', ']', '{',
'}',
            ';', ':', '\'', '"', ',', '<', '>', '?', '\\', '|', '~', '`', '\t',
'\n',
*/
static bool tags_check_symbol(const char *tags)
{
    for (size_t i = 0; i < strlen(tags); i++) {
        char c = tags[i];
        if (c == '^' || c == '=' || c == '[' || c == ']' || c == '{' ||
            c == '}' || c == ';' || c == ':' || c == '\'' || c == '"' ||
            c == '<' || c == '>' || c == '?' || c == '\\' || c == '|' ||
            c == '~' || c == '`' || c == '\t' || c == '\n') {
            return false;
        }
    }

    return true;
}

void handle_add_adapter(nng_aio *aio)
{
    neu_plugin_t *plugin = neu_rest_get_plugin();

    NEU_PROCESS_HTTP_REQUEST_VALIDATE_JWT(
        aio, neu_json_add_node_req_t, neu_json_decode_add_node_req, {
            if (strlen(req->name) >= NEU_NODE_NAME_LEN) {
                CHECK_NODE_NAME_LENGTH_ERR;
            } else if (req->tags != NULL && !tags_check_symbol(req->tags)) {
                NEU_JSON_RESPONSE_ERROR(NEU_ERR_NODE_TAGS_INVALID, {
                    neu_http_response(aio, error_code.error, result_error);
                });
            } else if (req->tags != NULL && tags_length(req->tags) > 5) {
                NEU_JSON_RESPONSE_ERROR(NEU_ERR_NODE_TAGS_TOO_MANY, {
                    neu_http_response(aio, error_code.error, result_error);
                });
            } else if (strcmp(req->name, "monitor") == 0 ||
                       strcmp(req->name, "DataStorage") == 0) {
                CHECK_NODE_SINGLE_ERR;
            } else if (0 ==
                           strncmp(req->plugin, MQTT_V2_MODULE_NAME,
                                   sizeof(MQTT_V2_MODULE_NAME)) &&
                       !mqtt_v2_device_name_valid(req->name)) {
                NEU_JSON_RESPONSE_ERROR(NEU_ERR_MQTT_V2_DEVICE_NAME_INVALID, {
                    neu_http_response(aio, NEU_ERR_MQTT_V2_DEVICE_NAME_INVALID,
                                      result_error);
                });
            } else {
                int                ret    = 0;
                neu_reqresp_head_t header = { 0 };
                neu_req_add_node_t cmd    = { 0 };
                header.otel_trace_type    = NEU_OTEL_TRACE_TYPE_REST_COMM;

                header.ctx  = aio;
                header.type = NEU_REQ_ADD_NODE;
                strncpy(cmd.node, req->name, NEU_NODE_NAME_LEN - 1);
                strncpy(cmd.plugin, req->plugin, NEU_PLUGIN_NAME_LEN - 1);
                cmd.setting  = req->setting;
                cmd.tags     = req->tags;
                req->setting = NULL; // moved
                req->tags    = NULL; // moved
                ret          = neu_plugin_op(plugin, header, &cmd);
                if (ret != 0) {
                    neu_req_add_node_fini(&cmd);
                    NEU_JSON_RESPONSE_ERROR(NEU_ERR_IS_BUSY, {
                        neu_http_response(aio, NEU_ERR_IS_BUSY, result_error);
                    });
                }
            }
        })
}

static inline int send_node_update_req(nng_aio *                   aio,
                                       neu_json_update_node_req_t *req)
{
    neu_plugin_t *plugin = neu_rest_get_plugin();

    int len = strlen(req->name);
    if (NEU_NODE_NAME_LEN <= len) {
        return NEU_ERR_NODE_NAME_TOO_LONG;
    }

    len = strlen(req->new_name);
    if (NEU_NODE_NAME_LEN <= len) {
        return NEU_ERR_NODE_NAME_TOO_LONG;
    } else if (0 == len) {
        return NEU_ERR_NODE_NAME_EMPTY;
    }

    if (strcmp(req->new_name, "monitor") == 0 ||
        strcmp(req->name, "monitor") == 0 ||
        strcmp(req->new_name, "DataStorage") == 0 ||
        strcmp(req->name, "DataStorage") == 0) {
        return NEU_ERR_NODE_NOT_ALLOW_UPDATE;
    }

    neu_req_update_node_t cmd = { 0 };
    strncpy(cmd.node, req->name, NEU_NODE_NAME_LEN - 1);
    strncpy(cmd.new_name, req->new_name, NEU_NODE_NAME_LEN - 1);

    neu_reqresp_head_t header = {
        .ctx             = aio,
        .type            = NEU_REQ_UPDATE_NODE,
        .otel_trace_type = NEU_OTEL_TRACE_TYPE_REST_COMM,
    };

    if (0 != neu_plugin_op(plugin, header, &cmd)) {
        return NEU_ERR_IS_BUSY;
    }

    return 0;
}

void handle_update_adapter(nng_aio *aio)
{
    NEU_PROCESS_HTTP_REQUEST_VALIDATE_JWT(
        aio, neu_json_update_node_req_t, neu_json_decode_update_node_req, {
            int ret = send_node_update_req(aio, req);
            if (0 != ret) {
                NEU_JSON_RESPONSE_ERROR(
                    ret, { neu_http_response(aio, ret, result_error); });
            }
        })
}

void handle_del_adapter(nng_aio *aio)
{
    neu_plugin_t *plugin = neu_rest_get_plugin();

    NEU_PROCESS_HTTP_REQUEST_VALIDATE_JWT(
        aio, neu_json_del_node_req_t, neu_json_decode_del_node_req, {
            if (strlen(req->name) >= NEU_NODE_NAME_LEN) {
                CHECK_NODE_NAME_LENGTH_ERR;
            } else {
                int                ret    = 0;
                neu_reqresp_head_t header = { 0 };
                neu_req_del_node_t cmd    = { 0 };
                header.otel_trace_type    = NEU_OTEL_TRACE_TYPE_REST_COMM;

                header.ctx  = aio;
                header.type = NEU_REQ_DEL_NODE;
                strncpy(cmd.node, req->name, NEU_NODE_NAME_LEN - 1);
                ret = neu_plugin_op(plugin, header, &cmd);
                if (ret != 0) {
                    NEU_JSON_RESPONSE_ERROR(NEU_ERR_IS_BUSY, {
                        neu_http_response(aio, NEU_ERR_IS_BUSY, result_error);
                    });
                }
            }
        })
}

void handle_get_adapter(nng_aio *aio)
{
    int  ret                                                      = 0;
    char plugin_name[NEU_PLUGIN_FILTER_MAX * NEU_PLUGIN_NAME_LEN] = { 0 };
    char node_name[NEU_NODE_NAME_LEN]                             = { 0 };
    char group_name[NEU_GROUP_NAME_LEN]                           = { 0 };

    neu_plugin_t *     plugin    = neu_rest_get_plugin();
    neu_node_type_e    node_type = { 0 };
    neu_req_get_node_t cmd       = { 0 };
    neu_reqresp_head_t header    = {
        .ctx             = aio,
        .type            = NEU_REQ_GET_NODE,
        .otel_trace_type = NEU_OTEL_TRACE_TYPE_REST_COMM,
    };

    NEU_VALIDATE_JWT(aio);

    if (neu_http_get_param_node_type(aio, "type", &node_type) != 0) {
        NEU_JSON_RESPONSE_ERROR(NEU_ERR_PARAM_IS_WRONG, {
            neu_http_response(aio, error_code.error, result_error);
        })
        return;
    }

    ssize_t plugin_len =
        neu_http_get_param_str(aio, "plugin", plugin_name, sizeof(plugin_name));
    if (plugin_len > 0) {
        if (plugin_len >= (ssize_t) sizeof(plugin_name)) {
            NEU_JSON_RESPONSE_ERROR(NEU_ERR_PARAM_IS_WRONG, {
                neu_http_response(aio, error_code.error, result_error);
            })
            return;
        }

        char *save = NULL;
        char *p    = strtok_r(plugin_name, ",", &save);
        while (p != NULL) {
            while (' ' == *p || '\t' == *p) {
                p++;
            }
            size_t len = strlen(p);
            while (len > 0 && (' ' == p[len - 1] || '\t' == p[len - 1])) {
                p[--len] = '\0';
            }
            if (len == 0) {
                p = strtok_r(NULL, ",", &save);
                continue;
            }
            if (cmd.n_plugin >= NEU_PLUGIN_FILTER_MAX) {
                NEU_JSON_RESPONSE_ERROR(NEU_ERR_PARAM_IS_WRONG, {
                    neu_http_response(aio, error_code.error, result_error);
                })
                return;
            }
            strncpy(cmd.plugin[cmd.n_plugin], p, NEU_PLUGIN_NAME_LEN - 1);
            cmd.n_plugin++;
            p = strtok_r(NULL, ",", &save);
        }
    }

    if (neu_http_get_param_str(aio, "node", node_name, sizeof(node_name)) > 0) {
        strncpy(cmd.node, node_name, NEU_NODE_NAME_LEN - 1);
    }

    if (neu_http_get_param_str(aio, "group", group_name, sizeof(group_name)) >
        0) {
        strncpy(cmd.query.q_group_name, group_name, NEU_GROUP_NAME_LEN - 1);
    }

    uintmax_t query_state = 0;
    if (neu_http_get_param_uintmax(aio, "state", &query_state) == 0) {
        if (query_state == 1 || query_state == 2 || query_state == 3 ||
            query_state == 4) {
            cmd.query.q_state = true;
            cmd.query.state   = (int) query_state;
        }
    }

    uintmax_t query_link = 0;
    if (neu_http_get_param_uintmax(aio, "link", &query_link) == 0) {
        if (query_link == 0 || query_link == 1) {
            cmd.query.q_link = true;
            cmd.query.link   = (int) query_link;
        }
    }

    uintmax_t sort_delay = 0;
    if (neu_http_get_param_uintmax(aio, "delay", &sort_delay) == 0) {
        cmd.query.s_delay = true;
    }

    cmd.type = node_type;
    ret      = neu_plugin_op(plugin, header, &cmd);
    if (ret != 0) {
        NEU_JSON_RESPONSE_ERROR(NEU_ERR_IS_BUSY, {
            neu_http_response(aio, NEU_ERR_IS_BUSY, result_error);
        });
    }
}

void handle_get_adapter_resp(nng_aio *aio, neu_resp_get_node_t *nodes)
{
    neu_json_get_nodes_resp_t nodes_res = { 0 };
    char *                    result    = NULL;

    nodes_res.n_node = utarray_len(nodes->nodes);
    nodes_res.nodes =
        calloc(nodes_res.n_node, sizeof(neu_json_get_nodes_resp_node_t));

    utarray_foreach(nodes->nodes, neu_resp_node_info_t *, info)
    {
        int index = utarray_eltidx(nodes->nodes, info);

        nodes_res.nodes[index].name   = info->node;
        nodes_res.nodes[index].plugin = info->plugin;
        nodes_res.nodes[index].tags   = info->tags;
        nodes_res.nodes[index].support_import_tags =
            neu_plugin_support_import_tags_simple(info->plugin);
    }

    neu_json_encode_by_fn(&nodes_res, neu_json_encode_get_nodes_resp, &result);

    neu_http_ok(aio, result);

    free(result);
    free(nodes_res.nodes);
    utarray_free(nodes->nodes);
}

void handle_set_node_setting(nng_aio *aio)
{
    neu_plugin_t *plugin = neu_rest_get_plugin();

    NEU_PROCESS_HTTP_REQUEST_VALIDATE_JWT(
        aio, neu_json_node_setting_req_t, neu_json_decode_node_setting_req, {
            if (strlen(req->node) >= NEU_NODE_NAME_LEN) {
                CHECK_NODE_NAME_LENGTH_ERR;
            } else {
                int                    ret    = 0;
                neu_reqresp_head_t     header = { 0 };
                neu_req_node_setting_t cmd    = { 0 };
                header.otel_trace_type        = NEU_OTEL_TRACE_TYPE_REST_COMM;

                header.ctx  = aio;
                header.type = NEU_REQ_NODE_SETTING;
                strncpy(cmd.node, req->node, NEU_NODE_NAME_LEN - 1);
                cmd.setting  = req->setting;
                req->setting = NULL; // ownership moved
                ret          = neu_plugin_op(plugin, header, &cmd);
                if (ret != 0) {
                    NEU_JSON_RESPONSE_ERROR(NEU_ERR_IS_BUSY, {
                        neu_http_response(aio, NEU_ERR_IS_BUSY, result_error);
                    });
                }
            }
        })
}

void handle_get_node_setting(nng_aio *aio)
{
    neu_plugin_t *             plugin = neu_rest_get_plugin();
    char                       node_name[NEU_NODE_NAME_LEN] = { 0 };
    int                        ret                          = 0;
    neu_reqresp_head_t         header                       = { 0 };
    neu_req_get_node_setting_t cmd                          = { 0 };

    NEU_VALIDATE_JWT(aio);

    if (neu_http_get_param_str(aio, "node", node_name, sizeof(node_name)) <=
        0) {
        NEU_JSON_RESPONSE_ERROR(NEU_ERR_PARAM_IS_WRONG, {
            neu_http_response(aio, error_code.error, result_error);
        })
        return;
    }

    header.ctx             = aio;
    header.type            = NEU_REQ_GET_NODE_SETTING;
    header.otel_trace_type = NEU_OTEL_TRACE_TYPE_REST_COMM;
    strncpy(cmd.node, node_name, NEU_NODE_NAME_LEN - 1);

    ret = neu_plugin_op(plugin, header, &cmd);
    if (ret != 0) {
        NEU_JSON_RESPONSE_ERROR(NEU_ERR_IS_BUSY, {
            neu_http_response(aio, NEU_ERR_IS_BUSY, result_error);
        });
    }
}

void handle_get_node_setting_resp(nng_aio *                    aio,
                                  neu_resp_get_node_setting_t *setting)
{
    char *                           json_str = NULL;
    neu_json_get_node_setting_resp_t resp     = {
        .node    = setting->node,
        .setting = setting->setting,
    };

    if (0 !=
        neu_json_encode_by_fn(&resp, neu_json_encode_get_node_setting_resp,
                              &json_str)) {
        NEU_JSON_RESPONSE_ERROR(NEU_ERR_EINTERNAL, {
            neu_http_response(aio, error_code.error, result_error);
        })
    } else {
        neu_http_ok(aio, json_str);
    }

    free(setting->setting);
    free(json_str);
}

void handle_node_ctl(nng_aio *aio)
{
    neu_plugin_t *plugin = neu_rest_get_plugin();

    NEU_PROCESS_HTTP_REQUEST_VALIDATE_JWT(
        aio, neu_json_node_ctl_req_t, neu_json_decode_node_ctl_req, {
            if (strlen(req->node) >= NEU_NODE_NAME_LEN) {
                CHECK_NODE_NAME_LENGTH_ERR;
            } else {
                int                ret    = 0;
                neu_reqresp_head_t header = { 0 };
                neu_req_node_ctl_t cmd    = { 0 };
                header.otel_trace_type    = NEU_OTEL_TRACE_TYPE_REST_COMM;

                header.ctx  = aio;
                header.type = NEU_REQ_NODE_CTL;
                strncpy(cmd.node, req->node, NEU_NODE_NAME_LEN - 1);
                cmd.ctl = req->cmd;

                ret = neu_plugin_op(plugin, header, &cmd);
                if (ret != 0) {
                    NEU_JSON_RESPONSE_ERROR(NEU_ERR_IS_BUSY, {
                        neu_http_response(aio, NEU_ERR_IS_BUSY, result_error);
                    });
                }
            }
        })
}

void handle_get_node_state(nng_aio *aio)
{
    neu_plugin_t *           plugin = neu_rest_get_plugin();
    char                     node_name[NEU_NODE_NAME_LEN] = { 0 };
    int                      ret                          = 0;
    neu_reqresp_head_t       header                       = { 0 };
    neu_req_get_node_state_t cmd                          = { 0 };

    NEU_VALIDATE_JWT(aio);

    header.ctx             = aio;
    header.otel_trace_type = NEU_OTEL_TRACE_TYPE_REST_COMM;

    if (neu_http_get_param_str(aio, "node", node_name, sizeof(node_name)) <=
        0) {
        header.type = NEU_REQ_GET_NODES_STATE;
    } else {
        header.type = NEU_REQ_GET_NODE_STATE;
        strncpy(cmd.node, node_name, NEU_NODE_NAME_LEN - 1);
    }

    ret = neu_plugin_op(plugin, header, &cmd);
    if (ret != 0) {
        NEU_JSON_RESPONSE_ERROR(NEU_ERR_IS_BUSY, {
            neu_http_response(aio, NEU_ERR_IS_BUSY, result_error);
        });
    }
}

void handle_get_node_state_resp(nng_aio *aio, neu_resp_get_node_state_t *state)
{
    neu_json_get_node_state_resp_t res    = { 0 };
    char *                         result = NULL;

    res.link            = state->state.link;
    res.running         = state->state.running;
    res.rtt             = state->rtt;
    res.sub_group_count = state->sub_group_count;
    res.is_driver       = state->is_driver;
    res.log_level       = (char *) log_level_to_str(state->state.log_level);
    res.core_level      = (char *) log_level_to_str(state->core_level);

    neu_json_encode_by_fn(&res, neu_json_encode_get_node_state_resp, &result);

    neu_http_ok(aio, result);
    free(result);
}

void handle_get_nodes_state_resp(nng_aio *                   aio,
                                 neu_resp_get_nodes_state_t *states)
{
    neu_json_get_nodes_state_resp_t states_res = { 0 };
    char *                          result     = NULL;

    states_res.n_node = utarray_len(states->states);
    states_res.nodes =
        calloc(states_res.n_node, sizeof(neu_json_get_nodes_state_t));

    utarray_foreach(states->states, neu_nodes_state_t *, state)
    {
        int index                       = utarray_eltidx(states->states, state);
        states_res.nodes[index].name    = state->node;
        states_res.nodes[index].running = state->state.running;
        states_res.nodes[index].link    = state->state.link;
        states_res.nodes[index].rtt     = state->rtt;
        states_res.nodes[index].sub_group_count = state->sub_group_count;
        states_res.nodes[index].is_driver       = state->is_driver;
        states_res.nodes[index].log_level =
            (char *) log_level_to_str(state->state.log_level);
    }

    states_res.core_level = (char *) log_level_to_str(states->core_level);

    neu_json_encode_by_fn(&states_res, neu_json_encode_get_nodes_state_resp,
                          &result);

    neu_http_ok(aio, result);

    free(result);
    free(states_res.nodes);
    utarray_free(states->states);
}

static int json_to_gdatatags(neu_json_gtag_array_t *gtag_array,
                             neu_gdatatag_t **      gdatatags_p)
{
    neu_gdatatag_t *gdatatags = calloc(gtag_array->len, sizeof(neu_gdatatag_t));
    if (NULL == gdatatags) {
        return NEU_ERR_EINTERNAL;
    }

    for (int i = 0; i < gtag_array->len; i++) {
        strncpy(gdatatags[i].group, gtag_array->gtags[i].group,
                NEU_GROUP_NAME_LEN - 1);
        gdatatags[i].n_tag    = gtag_array->gtags[i].n_tag;
        gdatatags[i].interval = gtag_array->gtags[i].interval;
        gdatatags[i].tags =
            calloc(gtag_array->gtags[i].n_tag, sizeof(neu_datatag_t));

        for (int j = 0; j < gtag_array->gtags[i].n_tag; j++) {
            gdatatags[i].tags[j].attribute =
                gtag_array->gtags[i].tags[j].attribute;
            gdatatags[i].tags[j].type = gtag_array->gtags[i].tags[j].type;
            gdatatags[i].tags[j].precision =
                gtag_array->gtags[i].tags[j].precision;
            gdatatags[i].tags[j].decimal = gtag_array->gtags[i].tags[j].decimal;
            gdatatags[i].tags[j].bias    = gtag_array->gtags[i].tags[j].bias;
            gdatatags[i].tags[j].address = gtag_array->gtags[i].tags[j].address;
            gdatatags[i].tags[j].name    = gtag_array->gtags[i].tags[j].name;
            gdatatags[i].tags[j].unit    = gtag_array->gtags[i].tags[j].unit;
            if (gtag_array->gtags[i].tags[j].description != NULL) {
                gdatatags[i].tags[j].description =
                    gtag_array->gtags[i].tags[j].description;
            } else {
                gdatatags[i].tags[j].description = strdup("");
            }

            gtag_array->gtags[i].tags[j].address     = NULL; // moved
            gtag_array->gtags[i].tags[j].name        = NULL; // moved
            gtag_array->gtags[i].tags[j].description = NULL; // moved
            gtag_array->gtags[i].tags[j].unit        = NULL; // moved
        }
    }

    *gdatatags_p = gdatatags;
    return 0;
}

static int send_drivers(nng_aio *aio, neu_json_drivers_req_t *req)
{
    int           ret    = 0;
    neu_plugin_t *plugin = neu_rest_get_plugin();

    // fast check
    neu_strset_t node_seen  = NULL;
    neu_strset_t group_seen = NULL;
    neu_strset_t tag_seen   = NULL;
    for (int i = 0; i < req->n_driver; ++i) {
        neu_json_driver_t *driver = &req->drivers[i];
        if (strlen(driver->node.name) >= NEU_NODE_NAME_LEN) {
            ret = NEU_ERR_NODE_NAME_TOO_LONG;
            goto check_end;
        }
        if (driver->node.tags != NULL &&
            strlen(driver->node.tags) >= NEU_NODE_TAGS_LEN) {
            ret = NEU_ERR_NODE_TAGS_TOO_LONG;
            goto check_end;
        }

        if (strlen(driver->node.plugin) >= NEU_PLUGIN_NAME_LEN) {
            ret = NEU_ERR_PLUGIN_NAME_TOO_LONG;
            goto check_end;
        }
        if (driver->gtags.len > NEU_GROUP_MAX_PER_NODE) {
            ret = NEU_ERR_GROUP_MAX_GROUPS;
            goto check_end;
        }
        if (1 != neu_strset_add(&node_seen, driver->node.name)) {
            // duplicate node name
            ret = NEU_ERR_BODY_IS_WRONG;
            goto check_end;
        }
        for (int j = 0; j < driver->gtags.len; j++) {
            if (strlen(driver->gtags.gtags[j].group) >= NEU_GROUP_NAME_LEN) {
                ret = NEU_ERR_GROUP_NAME_TOO_LONG;
                goto check_end;
            }
            if (driver->gtags.gtags[j].interval < NEU_GROUP_INTERVAL_LIMIT) {
                ret = NEU_ERR_GROUP_PARAMETER_INVALID;
                goto check_end;
            }
            if (1 !=
                neu_strset_add(&group_seen, driver->gtags.gtags[j].group)) {
                // duplicate group name
                ret = NEU_ERR_BODY_IS_WRONG;
                goto check_end;
            }
            for (int k = 0; k < driver->gtags.gtags[j].n_tag; k++) {
                if (strlen(driver->gtags.gtags[j].tags[k].name) >=
                    NEU_TAG_NAME_LEN) {
                    ret = NEU_ERR_TAG_NAME_TOO_LONG;
                    goto check_end;
                }

                if (strlen(driver->gtags.gtags[j].tags[k].address) >=
                    NEU_TAG_ADDRESS_LEN) {
                    ret = NEU_ERR_TAG_ADDRESS_TOO_LONG;
                    goto check_end;
                }

                if (strlen(driver->gtags.gtags[j].tags[k].description) >=
                    NEU_TAG_DESCRIPTION_LEN) {
                    ret = NEU_ERR_TAG_DESCRIPTION_TOO_LONG;
                    goto check_end;
                }

                if (driver->gtags.gtags[j].tags[k].precision >
                    NEU_TAG_FLOAG_PRECISION_MAX) {
                    ret = NEU_ERR_TAG_PRECISION_INVALID;
                    goto check_end;
                }

                if (1 !=
                    neu_strset_add(&tag_seen,
                                   driver->gtags.gtags[j].tags[k].name)) {
                    // duplicate tag name
                    ret = NEU_ERR_BODY_IS_WRONG;
                    goto check_end;
                }
            }
            neu_strset_free(&tag_seen);
        }
        neu_strset_free(&group_seen);
    }
check_end:
    neu_strset_free(&node_seen);
    neu_strset_free(&group_seen);
    neu_strset_free(&tag_seen);
    if (0 != ret) {
        return ret;
    }

    neu_reqresp_head_t header = {
        .ctx             = aio,
        .type            = NEU_REQ_ADD_DRIVERS,
        .otel_trace_type = NEU_OTEL_TRACE_TYPE_REST_COMM,
    };

    neu_req_driver_array_t cmd = { 0 };
    cmd.drivers                = calloc(req->n_driver, sizeof(cmd.drivers[0]));
    if (NULL == cmd.drivers) {
        return NEU_ERR_EINTERNAL;
    }

    for (int i = 0; i < req->n_driver; ++i) {
        neu_json_driver_t *driver = &req->drivers[i];
        cmd.drivers[i].node       = driver->node.name;
        cmd.drivers[i].plugin     = driver->node.plugin;
        cmd.drivers[i].setting    = driver->node.setting;
        cmd.drivers[i].n_group    = driver->gtags.len;
        cmd.drivers[i].tags       = driver->node.tags;
        cmd.drivers[i].n_property = driver->n_property;
        cmd.drivers[i].properties = driver->properties;
        driver->node.name         = NULL; // moved
        driver->node.plugin       = NULL; // moved
        driver->node.setting      = NULL; // moved
        driver->node.tags         = NULL; // moved
        driver->n_property        = 0;    // moved
        driver->properties        = NULL; // moved
        cmd.n_driver += 1;

        ret = json_to_gdatatags(&driver->gtags, &cmd.drivers[i].groups);
        if (0 != ret) {
            neu_req_driver_array_fini(&cmd);
            return ret;
        }
    }

    if (0 != neu_plugin_op(plugin, header, &cmd)) {
        neu_req_driver_array_fini(&cmd);
        return NEU_ERR_IS_BUSY;
    }

    return 0;
}

void handle_put_drivers(nng_aio *aio)
{
    NEU_PROCESS_HTTP_REQUEST_VALIDATE_JWT(
        aio, neu_json_drivers_req_t, neu_json_decode_drivers_req, {
            int ret = send_drivers(aio, req);
            if (ret != 0) {
                NEU_JSON_RESPONSE_ERROR(
                    ret, { neu_http_response(aio, ret, result_error); });
            }
        })
}

void handle_add_node_properties(nng_aio *aio)
{
    NEU_PROCESS_HTTP_REQUEST_VALIDATE_JWT(
        aio, neu_json_add_node_properties_req_t,
        neu_json_decode_add_node_properties_req, {
            neu_reqresp_head_t            header = { 0 };
            neu_req_add_node_properties_t cmd    = { 0 };
            header.ctx                           = aio;
            header.type                          = NEU_REQ_ADD_NODE_PROPERTIES;
            header.otel_trace_type = NEU_OTEL_TRACE_TYPE_REST_COMM;
            strcpy(cmd.node, req->node);
            cmd.properties  = req->properties;
            cmd.n_property  = req->n_property;
            req->properties = NULL;
            req->n_property = 0;
            if (neu_plugin_op(neu_rest_get_plugin(), header, &cmd) != 0) {
                neu_req_add_node_properties_fini(&cmd);
                NEU_JSON_RESPONSE_ERROR(NEU_ERR_IS_BUSY, {
                    neu_http_response(aio, error_code.error, result_error);
                });
            }
        })
}

void handle_delete_node_properties(nng_aio *aio)
{
    NEU_PROCESS_HTTP_REQUEST_VALIDATE_JWT(
        aio, neu_json_delete_node_properties_req_t,
        neu_json_decode_delete_node_properties_req, {
            neu_reqresp_head_t               header = { 0 };
            neu_req_delete_node_properties_t cmd    = { 0 };
            header.ctx                              = aio;
            header.type            = NEU_REQ_DELETE_NODE_PROPERTIES;
            header.otel_trace_type = NEU_OTEL_TRACE_TYPE_REST_COMM;
            strcpy(cmd.node, req->node);
            cmd.keys   = req->keys;
            cmd.n_key  = req->n_key;
            req->keys  = NULL;
            req->n_key = 0;
            if (neu_plugin_op(neu_rest_get_plugin(), header, &cmd) != 0) {
                neu_req_delete_node_properties_fini(&cmd);
                NEU_JSON_RESPONSE_ERROR(NEU_ERR_IS_BUSY, {
                    neu_http_response(aio, error_code.error, result_error);
                });
            }
        })
}

void handle_update_node_property(nng_aio *aio)
{
    NEU_PROCESS_HTTP_REQUEST_VALIDATE_JWT(
        aio, neu_json_update_node_property_req_t,
        neu_json_decode_update_node_property_req, {
            neu_reqresp_head_t             header = { 0 };
            neu_req_update_node_property_t cmd    = { 0 };
            header.ctx                            = aio;
            header.type            = NEU_REQ_UPDATE_NODE_PROPERTY;
            header.otel_trace_type = NEU_OTEL_TRACE_TYPE_REST_COMM;
            strcpy(cmd.node, req->node);
            cmd.property             = req->property;
            req->property.key        = NULL;
            req->property.value_json = NULL;
            if (neu_plugin_op(neu_rest_get_plugin(), header, &cmd) != 0) {
                neu_req_update_node_property_fini(&cmd);
                NEU_JSON_RESPONSE_ERROR(NEU_ERR_IS_BUSY, {
                    neu_http_response(aio, error_code.error, result_error);
                });
            }
        })
}

void handle_get_node_properties(nng_aio *aio)
{
    NEU_VALIDATE_JWT(aio);

    neu_req_get_node_properties_t cmd = { 0 };
    ssize_t                       length =
        neu_http_get_param_str(aio, "node", cmd.node, sizeof(cmd.node));
    if (length <= 0 || length >= (ssize_t) sizeof(cmd.node) ||
        strlen(cmd.node) != (size_t) length) {
        NEU_JSON_RESPONSE_ERROR(NEU_ERR_PARAM_IS_WRONG, {
            neu_http_response(aio, error_code.error, result_error);
        });
        return;
    }
    neu_reqresp_head_t header = {
        .ctx             = aio,
        .type            = NEU_REQ_GET_NODE_PROPERTIES,
        .otel_trace_type = NEU_OTEL_TRACE_TYPE_REST_COMM,
    };
    if (neu_plugin_op(neu_rest_get_plugin(), header, &cmd) != 0) {
        NEU_JSON_RESPONSE_ERROR(NEU_ERR_IS_BUSY, {
            neu_http_response(aio, error_code.error, result_error);
        });
    }
}

void handle_get_node_properties_resp(nng_aio *                       aio,
                                     neu_resp_get_node_properties_t *properties)
{
    neu_json_get_node_properties_resp_t resp = {
        .n_property = properties->n_property,
        .properties = properties->properties,
    };
    char *result = NULL;
    if (neu_json_encode_get_node_properties_resp(&resp, &result) != 0) {
        NEU_JSON_RESPONSE_ERROR(NEU_ERR_EINTERNAL, {
            neu_http_response(aio, error_code.error, result_error);
        });
    } else {
        neu_http_ok(aio, result);
    }
    free(result);
    neu_resp_get_node_properties_fini(properties);
}

void handle_put_node_tag(nng_aio *aio)
{
    neu_plugin_t *plugin = neu_rest_get_plugin();

    NEU_PROCESS_HTTP_REQUEST_VALIDATE_JWT(
        aio, neu_json_update_node_tag_req_t,
        neu_json_decode_update_node_tag_req, {
            if (req->tags != NULL && !tags_check_symbol(req->tags)) {
                NEU_JSON_RESPONSE_ERROR(NEU_ERR_NODE_TAGS_INVALID, {
                    neu_http_response(aio, error_code.error, result_error);
                });
            } else if (req->tags != NULL && tags_length(req->tags) > 5) {
                NEU_JSON_RESPONSE_ERROR(NEU_ERR_NODE_TAGS_TOO_MANY, {
                    neu_http_response(aio, error_code.error, result_error);
                });
                neu_json_decode_update_node_tag_req_free(req);
            } else {
                neu_reqresp_head_t        header = { 0 };
                neu_req_update_node_tag_t cmd    = { 0 };
                header.ctx                       = aio;
                header.type                      = NEU_REQ_UPDATE_NODE_TAG;
                strncpy(cmd.node, req->name, NEU_NODE_NAME_LEN - 1);
                if (req->tags != NULL) {
                    strncpy(cmd.tags, req->tags, NEU_NODE_TAGS_LEN - 1);
                }
                int ret = neu_plugin_op(plugin, header, &cmd);
                if (ret != 0) {
                    NEU_JSON_RESPONSE_ERROR(NEU_ERR_IS_BUSY, {
                        neu_http_response(aio, NEU_ERR_IS_BUSY, result_error);
                    });
                }
            }
        })
}

typedef struct {
    char *node;
    char *name;
} neu_json_copy_node_req_t;

static int neu_json_decode_copy_node_req(char *                     buf,
                                         neu_json_copy_node_req_t **result)
{
    json_t *                  root = json_loads(buf, 0, NULL);
    json_t *                  node = NULL;
    json_t *                  name = NULL;
    neu_json_copy_node_req_t *req  = NULL;

    if (!json_is_object(root)) {
        json_decref(root);
        return -1;
    }
    node = json_object_get(root, "node");
    name = json_object_get(root, "name");
    if (!json_is_string(node) || !json_is_string(name) ||
        '\0' == json_string_value(node)[0] ||
        '\0' == json_string_value(name)[0]) {
        json_decref(root);
        return -1;
    }

    req = calloc(1, sizeof(*req));
    if (NULL == req) {
        json_decref(root);
        return -1;
    }
    req->node = strdup(json_string_value(node));
    req->name = strdup(json_string_value(name));
    json_decref(root);
    if (NULL == req->node || NULL == req->name) {
        free(req->node);
        free(req->name);
        free(req);
        return -1;
    }
    *result = req;
    return 0;
}

static void neu_json_decode_copy_node_req_free(neu_json_copy_node_req_t *req)
{
    if (NULL == req) {
        return;
    }
    free(req->node);
    free(req->name);
    free(req);
}

void handle_copy_node(nng_aio *aio)
{
    neu_plugin_t *plugin = neu_rest_get_plugin();

    NEU_PROCESS_HTTP_REQUEST_VALIDATE_JWT(
        aio, neu_json_copy_node_req_t, neu_json_decode_copy_node_req, {
            if (strlen(req->node) >= NEU_NODE_NAME_LEN ||
                strlen(req->name) >= NEU_NODE_NAME_LEN) {
                NEU_JSON_RESPONSE_ERROR(NEU_ERR_NODE_NAME_TOO_LONG, {
                    neu_http_response(aio, error_code.error, result_error);
                });
            } else {
                neu_reqresp_head_t  header = { 0 };
                neu_req_copy_node_t cmd    = { 0 };

                header.ctx             = aio;
                header.type            = NEU_REQ_COPY_NODE;
                header.otel_trace_type = NEU_OTEL_TRACE_TYPE_REST_COMM;
                strncpy(cmd.node, req->node, sizeof(cmd.node) - 1);
                strncpy(cmd.name, req->name, sizeof(cmd.name) - 1);
                if (0 != neu_plugin_op(plugin, header, &cmd)) {
                    NEU_JSON_RESPONSE_ERROR(NEU_ERR_IS_BUSY, {
                        neu_http_response(aio, NEU_ERR_IS_BUSY, result_error);
                    });
                }
            }
        })
}