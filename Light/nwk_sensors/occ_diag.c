#include "af.h"
#include "hal_utils.h"
#include "hal_occ_sensor.h"
#include "occ_diag.h"

#include "sl_zigbee_debug_print.h"

#define OCC_DIAG_HEADER_LENGTH  (5U)     /* ZCL header: frame control, mfg ID, sequence, command */

typedef struct
{
  uint32_t samples;
  uint32_t bad_samples;
  uint32_t first_bad_uptime_s;
  uint16_t bad_in_a_row;
  uint16_t pir_min;
  uint16_t pir_max;
  uint16_t first_bad_pir;
  uint16_t last_good_pir;
  uint16_t last_good_before_first_bad;
} occ_diag_stats_t;

static occ_diag_stats_t stats;

void occ_diag_reset(void)
{
  memset(&stats, 0, sizeof(stats));
  stats.pir_min = 0xFFFFU;
}

void occ_diag_on_sample(uint16_t pir, bool bad)
{
  // The static starts all zero: the first sample sets the minimum
  if(0UL == stats.samples)
  {
     stats.pir_min = 0xFFFFU;
  }

  if(0xFFFFFFFFUL != stats.samples)
  {
     stats.samples++;
  }
  if(pir < stats.pir_min)
  {
     stats.pir_min = pir;
  }
  if(pir > stats.pir_max)
  {
     stats.pir_max = pir;
  }

  if(bad)
  {
     if(0UL == stats.bad_samples)
     {
        stats.first_bad_pir = pir;
        stats.last_good_before_first_bad = stats.last_good_pir;
        stats.first_bad_uptime_s = get_time_ms() / 1000UL;
     }
     if(0xFFFFFFFFUL != stats.bad_samples)
     {
        stats.bad_samples++;
     }
     if(0xFFFFU != stats.bad_in_a_row)
     {
        stats.bad_in_a_row++;
     }
  }
  else
  {
     stats.last_good_pir = pir;
     stats.bad_in_a_row = 0U;
  }
}

static uint8_t put_16(uint8_t *message, uint8_t i, uint16_t value)
{
  message[i++] = GET_LSB_FROM_16(value);
  message[i++] = GET_MSB_FROM_16(value);
  return(i);
}

static uint8_t put_32(uint8_t *message, uint8_t i, uint32_t value)
{
  message[i++] = (uint8_t)(value & 0xFFUL);
  message[i++] = (uint8_t)((value >> 8) & 0xFFUL);
  message[i++] = (uint8_t)((value >> 16) & 0xFFUL);
  message[i++] = (uint8_t)((value >> 24) & 0xFFUL);
  return(i);
}

bool occ_diag_rx(sl_zigbee_af_cluster_command_t *cmd)
{
  // Unicast only, so a broadcast or group request doesn't get every light replying
  // at once.  Handled either way: nothing else uses this command.
  if(SL_ZIGBEE_INCOMING_UNICAST != cmd->type)
  {
     sl_zigbee_app_debug_println("OCC diag: request not unicast, ignored");
     return(true);
  }

  uint8_t message[OCC_DIAG_HEADER_LENGTH + OCC_DIAG_PAYLOAD_LENGTH] = {0};
  sl_802154_long_addr_t eui64;
  occ_info_t occ = {0};
  uint8_t flags = 0U;
  uint8_t i = 0U;

  sl_zigbee_af_get_eui64(eui64);
  hal_get_occ_sensor_info(&occ);

  if(hal_is_occ_sensor_running())
  {
     flags |= OCC_DIAG_FLAG_RUNNING;
  }
  if(occ.b_bad_occ_sensor)
  {
     flags |= OCC_DIAG_FLAG_BAD;
  }
  if(occ.b_occ_detected)
  {
     flags |= OCC_DIAG_FLAG_MOTION;
  }

  // ZCL header: a reply, with the request's sequence number
  message[i++] = (ZCL_CLUSTER_SPECIFIC_COMMAND | ZCL_FRAME_CONTROL_SERVER_TO_CLIENT |
                  ZCL_MANUFACTURER_SPECIFIC_MASK | ZCL_DISABLE_DEFAULT_RESPONSE_MASK);
  i = put_16(message, i, ADAPTIV_ZIGBEE_MFG_ID);
  message[i++] = cmd->seqNum;
  message[i++] = ZCL_ADAPTIV_OCC_DIAG_COMMAND_ID;

  // Payload.  The EUI64 is stored low byte first.
  message[i++] = eui64[0];
  message[i++] = eui64[1];
  message[i++] = eui64[2];
  message[i++] = eui64[3];
  i = put_32(message, i, get_time_ms() / 1000UL);
  message[i++] = (uint8_t)OCC_DIAG_LAYOUT_VERSION;
  message[i++] = flags;
  i = put_16(message, i, occ.present_pir_data);
  i = put_16(message, i, occ.pir_temperature);
  i = put_16(message, i, (0UL == stats.samples) ? 0xFFFFU : stats.pir_min);
  i = put_16(message, i, stats.pir_max);
  i = put_32(message, i, stats.samples);
  i = put_32(message, i, stats.bad_samples);
  i = put_16(message, i, stats.bad_in_a_row);
  i = put_16(message, i, stats.first_bad_pir);
  i = put_16(message, i, stats.last_good_before_first_bad);
  i = put_32(message, i, stats.first_bad_uptime_s);
  i = put_16(message, i, occ.running_average);
  i = put_16(message, i, occ.occ_threshold);

  sl_zigbee_aps_frame_t apsFrame =
  {
     .profileId = cmd->apsFrame->profileId,
     .clusterId = ZCL_ADAPTIV_DEBUG_CLUSTER_ID,
     .sourceEndpoint = cmd->apsFrame->destinationEndpoint,
     .destinationEndpoint = cmd->apsFrame->sourceEndpoint,
     .options = (sl_zigbee_aps_option_t)(SL_ZIGBEE_APS_OPTION_RETRY | SL_ZIGBEE_APS_OPTION_ENABLE_ROUTE_DISCOVERY),
     .radius = ZA_MAX_HOPS,
     .groupId = 0,
  };

  sl_status_t status = sl_zigbee_af_send_unicast(SL_ZIGBEE_OUTGOING_DIRECT,
                                                 cmd->source,
                                                 &apsFrame,
                                                 (uint16_t)i,
                                                 message);
  if(SL_STATUS_OK != status)
  {
     sl_zigbee_app_debug_println("ERR OCC diag reply 0x%X", status);
  }
  return(true);
}
