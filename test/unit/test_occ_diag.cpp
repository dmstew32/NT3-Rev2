#include <gtest/gtest.h>
#include <vector>
#include "fff.h"

/*
 * occ_diag.c: occupancy sensor counts, and the reply to a diagnostics request.
 */

extern "C" {
#include "nt3_test_stubs.h"
#include "hal_occ_sensor.h"
#include "../../Light/nwk_sensors/occ_diag.h"
}

DEFINE_FFF_GLOBALS

extern "C" {
FAKE_VALUE_FUNC(uint32_t, get_time_ms);
FAKE_VOID_FUNC(sl_zigbee_af_get_eui64, uint8_t *);
FAKE_VALUE_FUNC(sl_status_t, sl_zigbee_af_send_unicast, sl_zigbee_outgoing_message_type_t, uint16_t,
                sl_zigbee_aps_frame_t *, uint16_t, uint8_t *);
FAKE_VOID_FUNC(hal_get_occ_sensor_info, occ_info_t *);
FAKE_VALUE_FUNC(bool, hal_is_occ_sensor_running);
FAKE_VOID_FUNC_VARARG(sl_zigbee_app_debug_println, const char *, ...);
FAKE_VOID_FUNC_VARARG(sl_zigbee_app_debug_print, const char *, ...);
}

static std::vector<uint8_t> m_bytes;
static sl_zigbee_aps_frame_t m_aps;
static uint16_t m_to;
static occ_info_t m_occ;

static void eui(uint8_t *e)
{
    const uint8_t bytes[8] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88 };
    memcpy(e, bytes, sizeof(bytes));
}

static void occ_info(occ_info_t *info)
{
    *info = m_occ;
}

static sl_status_t unicast(sl_zigbee_outgoing_message_type_t, uint16_t to, sl_zigbee_aps_frame_t *aps,
                           uint16_t length, uint8_t *message)
{
    m_to = to;
    m_aps = *aps;
    m_bytes.assign(message, message + length);
    return SL_STATUS_OK;
}

class OccDiag : public ::testing::Test
{
protected:
    sl_zigbee_aps_frame_t request_aps = {};
    std::vector<uint8_t> request_bytes;
    sl_zigbee_af_cluster_command_t cmd = {};

    void SetUp() override
    {
        RESET_FAKE(get_time_ms); RESET_FAKE(sl_zigbee_af_get_eui64); RESET_FAKE(sl_zigbee_af_send_unicast);
        RESET_FAKE(hal_get_occ_sensor_info); RESET_FAKE(hal_is_occ_sensor_running);
        RESET_FAKE(sl_zigbee_app_debug_println); RESET_FAKE(sl_zigbee_app_debug_print);
        FFF_RESET_HISTORY();
        sl_zigbee_af_get_eui64_fake.custom_fake = eui;
        sl_zigbee_af_send_unicast_fake.custom_fake = unicast;
        hal_get_occ_sensor_info_fake.custom_fake = occ_info;
        hal_is_occ_sensor_running_fake.return_val = true;
        get_time_ms_fake.return_val = 70000000UL;     // 70000 s = 0x00011170
        memset(&m_occ, 0, sizeof(m_occ));
        m_bytes.clear();
        occ_diag_reset();

        // A unicast request from node 0x1234, endpoint 2, to this light's endpoint 1
        request_aps.profileId = HA_PROFILE_ID;
        request_aps.clusterId = ZCL_ADAPTIV_DEBUG_CLUSTER_ID;
        request_aps.sourceEndpoint = 2;
        request_aps.destinationEndpoint = LIGHT_ENDPOINT;
        request_bytes = { (ZCL_CLUSTER_SPECIFIC_COMMAND | ZCL_MANUFACTURER_SPECIFIC_MASK),
                          0x74, 0x15, 0x37, ZCL_ADAPTIV_OCC_DIAG_COMMAND_ID };
        cmd.apsFrame = &request_aps;
        cmd.type = SL_ZIGBEE_INCOMING_UNICAST;
        cmd.source = 0x1234;
        cmd.buffer = request_bytes.data();
        cmd.bufLen = (uint16_t)request_bytes.size();
        cmd.mfgSpecific = true;
        cmd.mfgCode = ADAPTIV_ZIGBEE_MFG_ID;
        cmd.seqNum = 0x37;
        cmd.commandId = ZCL_ADAPTIV_OCC_DIAG_COMMAND_ID;
        cmd.payloadStartIndex = 5;
    }

    // The reply's payload, after the 5 byte ZCL header
    std::vector<uint8_t> reply(void)
    {
        EXPECT_TRUE(occ_diag_rx(&cmd));
        EXPECT_EQ(5u + OCC_DIAG_PAYLOAD_LENGTH, m_bytes.size());
        if(m_bytes.size() < 5u)
        {
            return {};
        }
        return std::vector<uint8_t>(m_bytes.begin() + 5, m_bytes.end());
    }

    static uint16_t u16(const std::vector<uint8_t> &p, size_t i) { return (uint16_t)(p[i] | (p[i + 1] << 8)); }
    static uint32_t u32(const std::vector<uint8_t> &p, size_t i)
    {
        return (uint32_t)p[i] | ((uint32_t)p[i + 1] << 8) | ((uint32_t)p[i + 2] << 16) | ((uint32_t)p[i + 3] << 24);
    }
};

/* --------------------------------------------------------------- the reply */
TEST_F(OccDiag, TheReplyBytes)
{
    m_occ.present_pir_data = 0x2001;
    m_occ.pir_temperature = 0x1A2B;
    m_occ.running_average = 0x2003;
    m_occ.occ_threshold = 0x0028;
    m_occ.b_occ_detected = 1;

    get_time_ms_fake.return_val = 5000UL;     // first bad at 5 s
    occ_diag_on_sample(0x2000, false);
    occ_diag_on_sample(0x0100, true);
    occ_diag_on_sample(0x2010, false);
    get_time_ms_fake.return_val = 70000000UL;

    ASSERT_TRUE(occ_diag_rx(&cmd));

    EXPECT_EQ(0x1234, m_to);
    EXPECT_EQ(HA_PROFILE_ID, m_aps.profileId);
    EXPECT_EQ(ZCL_ADAPTIV_DEBUG_CLUSTER_ID, m_aps.clusterId);
    EXPECT_EQ(LIGHT_ENDPOINT, m_aps.sourceEndpoint);
    EXPECT_EQ(2, m_aps.destinationEndpoint);

    const std::vector<uint8_t> expected = {
        (ZCL_CLUSTER_SPECIFIC_COMMAND | ZCL_FRAME_CONTROL_SERVER_TO_CLIENT |
         ZCL_MANUFACTURER_SPECIFIC_MASK | ZCL_DISABLE_DEFAULT_RESPONSE_MASK),
        0x74, 0x15, 0x37, 0xD8,            // manufacturer 0x1574, the request's sequence, command
        0x11, 0x22, 0x33, 0x44,            // EUI64, lower 4 bytes
        0x70, 0x11, 0x01, 0x00,            // uptime 70000 s
        0x01,                              // layout version
        0x05,                              // running, motion
        0x01, 0x20,                        // PIR latest
        0x2B, 0x1A,                        // temperature latest
        0x00, 0x01,                        // PIR min
        0x10, 0x20,                        // PIR max
        0x03, 0x00, 0x00, 0x00,            // readings
        0x01, 0x00, 0x00, 0x00,            // bad readings
        0x00, 0x00,                        // bad in a row
        0x00, 0x01,                        // first bad
        0x00, 0x20,                        // last good before it
        0x05, 0x00, 0x00, 0x00,            // first bad at 5 s
        0x03, 0x20,                        // running average
        0x28, 0x00,                        // threshold
    };
    EXPECT_EQ(expected, m_bytes);
}

TEST_F(OccDiag, BeforeAnyReadingsTheMinIsFFFFAndTheCountsAreZero)
{
    hal_is_occ_sensor_running_fake.return_val = false;
    std::vector<uint8_t> p = reply();
    ASSERT_EQ(OCC_DIAG_PAYLOAD_LENGTH, p.size());
    EXPECT_EQ(0x00, p[9]);                 // flags: not running
    EXPECT_EQ(0xFFFF, u16(p, 14));
    EXPECT_EQ(0x0000, u16(p, 16));
    EXPECT_EQ(0u, u32(p, 18));
    EXPECT_EQ(0u, u32(p, 22));
    EXPECT_EQ(0x0000, u16(p, 30));
}

TEST_F(OccDiag, TheBadFlagComesFromTheSensor)
{
    m_occ.b_bad_occ_sensor = 1;
    std::vector<uint8_t> p = reply();
    ASSERT_EQ(OCC_DIAG_PAYLOAD_LENGTH, p.size());
    EXPECT_EQ(OCC_DIAG_FLAG_RUNNING | OCC_DIAG_FLAG_BAD, p[9]);
}

TEST_F(OccDiag, ARefusedSendIsStillHandled)
{
    sl_zigbee_af_send_unicast_fake.custom_fake = nullptr;
    sl_zigbee_af_send_unicast_fake.return_val = (sl_status_t)0x0C;
    EXPECT_TRUE(occ_diag_rx(&cmd));
    EXPECT_EQ(1u, sl_zigbee_af_send_unicast_fake.call_count);
}

TEST_F(OccDiag, ABroadcastOrGroupRequestGetsNoReply)
{
    cmd.type = (sl_zigbee_incoming_message_type_t)(SL_ZIGBEE_INCOMING_UNICAST + 1);
    EXPECT_TRUE(occ_diag_rx(&cmd));
    cmd.type = (sl_zigbee_incoming_message_type_t)(SL_ZIGBEE_INCOMING_UNICAST + 3);
    EXPECT_TRUE(occ_diag_rx(&cmd));
    EXPECT_EQ(0u, sl_zigbee_af_send_unicast_fake.call_count);
}

TEST_F(OccDiag, AnyPayloadInTheRequestIsIgnored)
{
    request_bytes.push_back(0xAA);
    request_bytes.push_back(0x55);
    cmd.buffer = request_bytes.data();
    cmd.bufLen = (uint16_t)request_bytes.size();
    std::vector<uint8_t> p = reply();
    EXPECT_EQ(OCC_DIAG_PAYLOAD_LENGTH, p.size());
}

/* --------------------------------------------------------------- the counts */
TEST_F(OccDiag, BadInARowResetsOnAGoodReading)
{
    occ_diag_on_sample(0x0000, true);
    occ_diag_on_sample(0x0000, true);
    occ_diag_on_sample(0x3FFF, true);
    EXPECT_EQ(3, u16(reply(), 26));
    occ_diag_on_sample(0x2000, false);
    std::vector<uint8_t> p = reply();
    EXPECT_EQ(0, u16(p, 26));
    EXPECT_EQ(3u, u32(p, 22));
    EXPECT_EQ(4u, u32(p, 18));
}

TEST_F(OccDiag, OnlyTheFirstBadReadingIsLatched)
{
    get_time_ms_fake.return_val = 2000UL;
    occ_diag_on_sample(0x2000, false);
    occ_diag_on_sample(0x2100, false);
    occ_diag_on_sample(0x3F00, true);
    get_time_ms_fake.return_val = 9000UL;
    occ_diag_on_sample(0x2200, false);
    occ_diag_on_sample(0x0050, true);

    std::vector<uint8_t> p = reply();
    EXPECT_EQ(0x3F00, u16(p, 28));         // first bad
    EXPECT_EQ(0x2100, u16(p, 30));         // the good reading just before it
    EXPECT_EQ(2u, u32(p, 32));             // at 2 s
    EXPECT_EQ(0x0050, u16(p, 14));         // min and max include the bad readings
    EXPECT_EQ(0x3F00, u16(p, 16));
}

TEST_F(OccDiag, BadFromTheStartHasNoGoodReadingBeforeIt)
{
    occ_diag_on_sample(0x0000, true);      // the first sample after boot
    std::vector<uint8_t> p = reply();
    EXPECT_EQ(0x0000, u16(p, 28));
    EXPECT_EQ(0x0000, u16(p, 30));
    EXPECT_EQ(1u, u32(p, 22));
}

TEST_F(OccDiag, BadInARowStopsAtFFFF)
{
    for(uint32_t i = 0; i < 0x10005UL; i++)
    {
        occ_diag_on_sample(0x0000, true);
    }
    std::vector<uint8_t> p = reply();
    EXPECT_EQ(0xFFFF, u16(p, 26));
    EXPECT_EQ(0x10005u, u32(p, 22));
}
