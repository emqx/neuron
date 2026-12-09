#include <gtest/gtest.h>
#include <string>

#include "adapter.h"
#include "utils/http.h"
#include <nng/nng.h>
#include <nng/supplemental/http/http.h>

#include "utils/log.h"

zlog_category_t *neuron = NULL;
#define INVAL ((size_t) -1)

typedef struct {
    const char *uri;
    const char *name;
    const char *val;
    size_t      len;
} query_param_data_t;

typedef struct {
    const char *uri;
    size_t      node_id;
    int         error;
} query_node_id_data_t;

typedef struct {
    const char *    uri;
    neu_node_type_e node_type;
    int             error;
} query_node_type_data_t;

TEST(HTTPTest, http_get_param)
{
    nng_aio *                aio    = NULL;
    nng_http_req *           req    = NULL;
    nng_url *                url    = NULL;
    size_t                   len    = 0;
    const query_param_data_t data[] = {
        { .uri = "/?node_id=1", .name = "xxxx", .val = NULL, .len = 0 },
        { .uri = "/?node_id=1", .name = "node", .val = NULL, .len = 0 },
        { .uri = "/?node_id=1", .name = "node=", .val = NULL, .len = 0 },
        { .uri = "/?node_id=1", .name = "node&", .val = NULL, .len = 0 },
        { .uri = "/?node_id=1", .name = "node_id=", .val = NULL, .len = 0 },
        { .uri = "/?node_id=1", .name = "id", .val = NULL, .len = 0 },

        { .uri = "/?node_id", .name = "node_id", .val = "", .len = 0 },
        { .uri = "/?node_id", .name = "id", .val = NULL, .len = 0 },
        { .uri = "/?node_id=", .name = "node_id", .val = "", .len = 0 },
        { .uri = "/?node_id=", .name = "id", .val = NULL, .len = 0 },
        { .uri = "/?node_id#", .name = "node_id", .val = "#", .len = 0 },
        { .uri = "/?node_id#", .name = "id", .val = NULL, .len = 0 },

        { .uri = "/?node_id=1", .name = "node_id", .val = "1", .len = 1 },
        { .uri = "/?node_id=1&", .name = "node_id", .val = "1", .len = 1 },
        { .uri = "/?node_id=1&", .name = "id", .val = NULL, .len = 0 },
        { .uri  = "/?node_id=1&type=1",
          .name = "node_id",
          .val  = "1",
          .len  = 1 },
    };

    nng_aio_alloc(&aio, NULL, NULL);
    nng_url_parse(&url, "http://127.0.0.1");
    nng_http_req_alloc(&req, url);

    for (uint64_t i = 0; i < sizeof(data) / sizeof(query_param_data_t); ++i) {
        nng_http_req_set_uri(req, (char *) data[i].uri);
        nng_aio_set_input(aio, 0, req);
        len             = 0;
        const char *val = neu_http_get_param(aio, data[i].name, &len);
        EXPECT_EQ(len, data[i].len);
        if (val && data[i].val) {
            EXPECT_EQ(strncmp(val, data[i].val, len), 0);
        } else {
            EXPECT_EQ(val, data[i].val);
        }
    }

    nng_aio_free(aio);
    nng_http_req_free(req);
    nng_url_free(url);
}

TEST(HTTPTest, http_get_param_str)
{
    nng_aio *     aio = NULL;
    nng_http_req *req = NULL;
    nng_url *     url = NULL;
    ssize_t       ret = 0;

    char buf[256] = { 0 };
    nng_aio_alloc(&aio, NULL, NULL);
    nng_url_parse(&url, "http://127.0.0.1");
    nng_http_req_alloc(&req, url);
    nng_aio_set_input(aio, 0, req);

    nng_http_req_set_uri(req, "/?node_id");
    ret = neu_http_get_param_str(aio, "group", buf, sizeof(buf));
    EXPECT_EQ(ret, -2);

    nng_http_req_set_uri(req, "/?group");
    ret = neu_http_get_param_str(aio, "group", buf, sizeof(buf));
    EXPECT_EQ(ret, 0);
    EXPECT_EQ(0, strcmp("", buf));

    nng_http_req_set_uri(req, "/?group=%EZ%BB%84");
    ret = neu_http_get_param_str(aio, "group", buf, 3);
    EXPECT_EQ(ret, -1);
    EXPECT_EQ(0, strcmp("", buf));

    nng_http_req_set_uri(req, "/?group=%E7%BB%84");
    ret = neu_http_get_param_str(aio, "group", buf, 4);
    EXPECT_EQ(ret, 3);
    EXPECT_EQ(0, strcmp("组", buf));

    nng_http_req_set_uri(req, "/?group=%E7%BB%84");
    ret = neu_http_get_param_str(aio, "group", buf, 3);
    EXPECT_EQ(ret, 3);
    EXPECT_EQ(0, strncmp("组", buf, 2));

    nng_aio_free(aio);
    nng_http_req_free(req);
    nng_url_free(url);
}

class HTTPResponseTest : public ::testing::Test {
protected:
    nng_aio *     aio = NULL;
    nng_http_req *req = NULL;
    nng_url *     url = NULL;

    void SetUp() override
    {
        ASSERT_EQ(nng_aio_alloc(&aio, NULL, NULL), 0);
        ASSERT_EQ(nng_url_parse(&url, "http://127.0.0.1/api/v2/write"), 0);
        ASSERT_EQ(nng_http_req_alloc(&req, url), 0);
        ASSERT_EQ(nng_http_req_set_method(req, "POST"), 0);
        nng_aio_set_input(aio, 0, req);
    }

    void TearDown() override
    {
        if (aio != NULL) {
            nng_aio_free(aio);
        }
        if (req != NULL) {
            nng_http_req_free(req);
        }
        if (url != NULL) {
            nng_url_free(url);
        }
    }

    void expect_response(neu_err_code_e code, uint16_t status)
    {
        char content[64] = { 0 };
        snprintf(content, sizeof(content), "{\"error\":%d}", (int) code);

        ASSERT_TRUE(nng_aio_begin(aio));
        EXPECT_EQ(neu_http_response(aio, code, content), 0);
        nng_aio_wait(aio);
        EXPECT_EQ(nng_aio_result(aio), 0);

        auto *res = (nng_http_res *) nng_aio_get_output(aio, 0);
        ASSERT_NE(res, nullptr);
        EXPECT_EQ(nng_http_res_get_status(res), status);

        void * data = NULL;
        size_t size = 0;
        nng_http_res_get_data(res, &data, &size);
        EXPECT_EQ(size, strlen(content));
        EXPECT_EQ(std::string((const char *) data, size), content);

        nng_aio_set_output(aio, 0, NULL);
        nng_http_res_free(res);
    }
};

TEST_F(HTTPResponseTest, device_not_responding_preserves_error)
{
    expect_response(NEU_ERR_PLUGIN_DEVICE_NOT_RESPONSE, NNG_HTTP_STATUS_OK);
    expect_response(NEU_ERR_SUCCESS, NNG_HTTP_STATUS_OK);
}

TEST_F(HTTPResponseTest, unknown_errors_return_internal_server_error)
{
    for (auto code : { (neu_err_code_e) 9999,
                       (neu_err_code_e)(NEU_ERR_PLUGIN_ERROR_END + 1) }) {
        expect_response(code, NNG_HTTP_STATUS_INTERNAL_SERVER_ERROR);
        expect_response(NEU_ERR_SUCCESS, NNG_HTTP_STATUS_OK);
    }
}

TEST_F(HTTPResponseTest, existing_status_mappings_are_preserved)
{
    expect_response(NEU_ERR_PLUGIN_WRITE_FAILURE, NNG_HTTP_STATUS_OK);
    expect_response(NEU_ERR_PLUGIN_DISCONNECTED, NNG_HTTP_STATUS_BAD_REQUEST);
    expect_response(NEU_ERR_TAG_NOT_EXIST, NNG_HTTP_STATUS_NOT_FOUND);
    expect_response(NEU_ERR_EINTERNAL, NNG_HTTP_STATUS_INTERNAL_SERVER_ERROR);
    expect_response(NEU_ERR_PLUGIN_ERROR_START, NNG_HTTP_STATUS_OK);
    expect_response((neu_err_code_e)(NEU_ERR_PLUGIN_ERROR_START + 1),
                    NNG_HTTP_STATUS_OK);
    expect_response(NEU_ERR_PLUGIN_ERROR_END, NNG_HTTP_STATUS_OK);
}

int main(int argc, char **argv)
{
    zlog_init("./config/dev.conf");
    neuron = zlog_get_category("neuron");
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}