#ifndef OCC_DIAG_H_
#define OCC_DIAG_H_

/*
 * Occupancy sensor diagnostics: on request, a light replies with the raw PIR and
 * temperature readings and counts of bad (out of range) readings since boot.
 *
 * Request: cluster ZCL_ADAPTIV_DEBUG_CLUSTER_ID (0xFCDB), command
 * ZCL_ADAPTIV_OCC_DIAG_COMMAND_ID (0xD8), manufacturer 0x1574, client to server,
 * unicast to the light's endpoint 1.  The payload is empty (any payload is ignored).
 * Broadcast and group requests are ignored, so that a whole network does not reply
 * at once.
 *
 * Reply: the same cluster and command, server to client, default response disabled,
 * unicast to the requester's address and endpoint, with the request's ZCL sequence
 * number.  All little endian:
 *
 *   0  u32  lower 4 bytes of this light's EUI64
 *   4  u32  uptime, seconds
 *   8  u8   layout version (OCC_DIAG_LAYOUT_VERSION)
 *   9  u8   flags: bit 0 = sensor running, bit 1 = latest reading bad,
 *                  bit 2 = motion detected on the latest reading
 *  10  u16  PIR, latest raw reading
 *  12  u16  temperature, latest raw reading (read every 5 s)
 *  14  u16  PIR, lowest reading since boot     (0xFFFF if no readings)
 *  16  u16  PIR, highest reading since boot    (0 if no readings)
 *  18  u32  readings since boot
 *  22  u32  bad readings since boot
 *  26  u16  bad readings in a row, now (stops at 0xFFFF)
 *  28  u16  PIR, the first bad reading                     \
 *  30  u16  PIR, the last good reading before it (0 = none) > valid if bad readings > 0
 *  32  u32  uptime of the first bad reading, seconds       /
 *  36  u16  running average of the PIR readings
 *  38  u16  occupancy threshold
 *
 * Readings are counted from the first sample after boot.  That first sample is
 * checked before the first sensor read has completed, so it is always 0 and counted
 * as bad: a healthy light reports 1 bad reading, with a first bad reading of 0 at
 * uptime 0.  Readings are counted only while the sensor is running.
 */

#include <stdbool.h>
#include <stdint.h>

#define OCC_DIAG_LAYOUT_VERSION       (1U)
#define OCC_DIAG_PAYLOAD_LENGTH       (40U)

#define OCC_DIAG_FLAG_RUNNING         (1U << 0)
#define OCC_DIAG_FLAG_BAD             (1U << 1)
#define OCC_DIAG_FLAG_MOTION          (1U << 2)

// Every sensor sample (hal_occ_sensor.c): the PIR reading checked, and whether it
// was out of range.
void occ_diag_on_sample(uint16_t pir, bool bad);

// Clears the counts (unit tests)
void occ_diag_reset(void);

// Incoming ZCL_ADAPTIV_OCC_DIAG_COMMAND_ID, client to server.  True = handled.
bool occ_diag_rx(sl_zigbee_af_cluster_command_t *cmd);

#endif /* OCC_DIAG_H_ */
