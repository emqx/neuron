#include "../../plugins/restful/adapter_handle.c"

zlog_category_t *neuron = NULL;

/* Exercise the import validation and conversion without a running gateway. */
int adapter_test_send_drivers(neu_json_drivers_req_t *req)
{
    return send_drivers(NULL, req);
}
