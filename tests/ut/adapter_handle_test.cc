#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include "define.h"
#include "errcodes.h"
#include "parser/neu_json_global_config.h"
#include "plugin.h"

int adapter_test_send_drivers(neu_json_drivers_req_t *req);

void *neu_rest_get_plugin()
{
    return NULL;
}
}

static int                      send_result;
static unsigned                 send_count;
static std::vector<std::string> sent_descriptions;

extern "C" int neu_plugin_op(neu_plugin_t *, neu_reqresp_head_t head,
                             void *data)
{
    EXPECT_EQ(NEU_REQ_ADD_DRIVERS, head.type);
    ++send_count;
    auto *cmd = static_cast<neu_req_driver_array_t *>(data);
    for (int i = 0; i < cmd->n_driver; ++i) {
        for (int j = 0; j < cmd->drivers[i].n_group; ++j) {
            auto &group = cmd->drivers[i].groups[j];
            for (int k = 0; k < group.n_tag; ++k) {
                EXPECT_NE(nullptr, group.tags[k].description);
                sent_descriptions.emplace_back(group.tags[k].description
                                                   ? group.tags[k].description
                                                   : "<null>");
            }
        }
    }
    if (send_result == 0) {
        // The receiver owns the transferred request only on success.
        neu_req_driver_array_fini(cmd);
    }
    return send_result;
}

class DriverImport : public testing::Test {
protected:
    void SetUp() override
    {
        send_result = 0;
        send_count  = 0;
        sent_descriptions.clear();
    }

    std::string tag(const std::string &description_field)
    {
        return R"({"name":"value","address":"1!400501","type":4,"attribute":3)" +
            description_field + "}";
    }

    void import_tags(const std::string &tags, int expected_error = 0)
    {
        std::string input =
            R"({"nodes":[{"name":"import_test","plugin":"Modbus TCP",)"
            R"("params":{"host":"127.0.0.1","port":5020},)"
            R"("groups":[{"group":"g","interval":200,"tags":[)" +
            tags + "]}]}]}";
        neu_json_drivers_req_t *decoded = nullptr;
        ASSERT_EQ(0, neu_json_decode_drivers_req(input.data(), &decoded));
        std::unique_ptr<neu_json_drivers_req_t,
                        decltype(&neu_json_decode_drivers_req_free)>
            req(decoded, neu_json_decode_drivers_req_free);
        EXPECT_EQ(expected_error, adapter_test_send_drivers(req.get()));
    }
};

TEST_F(DriverImport, OmittedDescriptionBecomesEmpty)
{
    import_tags(tag(""));
    EXPECT_EQ(1u, send_count);
    EXPECT_EQ((std::vector<std::string> { "" }), sent_descriptions);
}

TEST_F(DriverImport, EmptyDescription)
{
    import_tags(tag(R"(,"description":"")"));
    EXPECT_EQ(1u, send_count);
    EXPECT_EQ((std::vector<std::string> { "" }), sent_descriptions);
}

TEST_F(DriverImport, DescriptionPreserved)
{
    import_tags(tag(R"(,"description":"temperature")"));
    EXPECT_EQ(1u, send_count);
    EXPECT_EQ((std::vector<std::string> { "temperature" }), sent_descriptions);
}

TEST_F(DriverImport, MaximumDescriptionLength)
{
    std::string description(NEU_TAG_DESCRIPTION_LEN - 1, 'a');
    import_tags(tag(",\"description\":\"" + description + "\""));
    EXPECT_EQ(1u, send_count);
    EXPECT_EQ((std::vector<std::string> { description }), sent_descriptions);
}

TEST_F(DriverImport, OversizedDescriptionRejected)
{
    for (size_t length :
         { NEU_TAG_DESCRIPTION_LEN, NEU_TAG_DESCRIPTION_LEN + 1 }) {
        SCOPED_TRACE(length);
        import_tags(
            tag(",\"description\":\"" + std::string(length, 'a') + "\""),
            NEU_ERR_TAG_DESCRIPTION_TOO_LONG);
        EXPECT_EQ(0u, send_count);
        EXPECT_TRUE(sent_descriptions.empty());
    }
}

TEST_F(DriverImport, MixedDescriptions)
{
    import_tags(tag("") +
                R"(,{"name":"other","address":"1!400502","type":4,)"
                R"("attribute":3,"description":"other description"})");
    EXPECT_EQ(1u, send_count);
    EXPECT_EQ((std::vector<std::string> { "", "other description" }),
              sent_descriptions);
}

TEST_F(DriverImport, OmittedDescriptionSendFailureCleanup)
{
    send_result = -1;
    import_tags(tag(""), NEU_ERR_IS_BUSY);
    EXPECT_EQ(1u, send_count);
    EXPECT_EQ((std::vector<std::string> { "" }), sent_descriptions);
}
