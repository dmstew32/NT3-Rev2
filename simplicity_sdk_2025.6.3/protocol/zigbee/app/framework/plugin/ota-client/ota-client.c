/***************************************************************************//**
 * @file
 * @brief Zigbee Over-the-air bootload cluster for upgrading firmware and
 * downloading device specific file.
 *******************************************************************************
 * # License
 * <b>Copyright 2018 Silicon Laboratories Inc. www.silabs.com</b>
 *******************************************************************************
 *
 * The licensor of this software is Silicon Laboratories Inc. Your use of this
 * software is governed by the terms of Silicon Labs Master Software License
 * Agreement (MSLA) available at
 * www.silabs.com/about-us/legal/master-software-license-agreement. This
 * software is distributed to you in Source Code format and is governed by the
 * sections of the MSLA applicable to Source Code.
 *
 ******************************************************************************/

#include "app/framework/include/af.h"

#include "app/framework/util/util.h"
#include "app/framework/util/common.h"
#include "app/framework/plugin/ota-common/ota.h"

#include "app/framework/util/af-main.h"
#include "app/framework/util/service-discovery.h"

#include "app/framework/plugin/ota-storage-common/ota-storage.h"
#include "ota-client.h"
#include "ota-client-signature-verify.h"
#include "ota-client-page-request.h"
#include "stack/include/zigbee-security-manager.h"

#include "zap-cluster-command-parser.h"
#ifdef SL_COMPONENT_CATALOG_PRESENT
#include "sl_component_catalog.h"
#endif
#ifdef SL_CATALOG_ZIGBEE_PARTNER_LINK_KEY_EXCHANGE_PRESENT
  #include "partner-link-key-exchange.h"
#endif //SL_CATALOG_ZIGBEE_PARTNER_LINK_KEY_EXCHANGE_PRESENT
#ifdef SL_CATALOG_ZIGBEE_TEST_HARNESS_PRESENT
  #include "test-harness-config.h"
#endif //SL_CATALOG_ZIGBEE_TEST_HARNESS_PRESENT

#if defined(EZSP_HOST)
// For sl_zigbee_ieee_address_request()
  #include "app/util/zigbee-framework/zigbee-device-host.h"
#else
  #include "stack/include/sl_zigbee.h"
#endif
#ifdef ADAPTIV_LIGHT

#include "adaptiv_config.h"
#include "nwk_utils.h"
extern uint32_t get_time_ms(void);//JGR
#endif // ADAPTIV_LIGHT

#ifdef ADAPTIV_LIGHT
#include "ota_diag.h"
#if (OTA_DIAG_ENABLED == 1)
// Download timing, see ota_diag.h.  Uses the stack millisecond tick, the clock
// the OTA timer runs on.
#define OTA_DIAG 1
#define otaDiagNow() halCommonGetInt32uMillisecondTick()
#endif
#endif // ADAPTIV_LIGHT

// TODO: SL_ZIGBEE_AF_PLUGIN_OTA_CLIENT_SET_IMAGE_STAMP is no longer a
// plugin/component option
#if defined(SL_ZIGBEE_AF_PLUGIN_OTA_CLIENT_SET_IMAGE_STAMP)        \
  && !defined(EZSP_HOST)                                           \
  && defined(ZCL_USING_OTA_BOOTLOAD_CLUSTER_IMAGE_STAMP_ATTRIBUTE) \
  && !defined(SL_ZIGBEE_TEST)

    #define USE_IMAGE_STAMP
    #include "hal/micro/cortexm3/memmap.h"
    #include "hal/micro/cortexm3/memmap-tables.h"
#endif

//------------------------------------------------------------------------------
// Globals
// Caution: Do not change order of enum below as there are >/< comparison checks
// with these values
enum BootloadState{
  BOOTLOAD_STATE_NONE,
  BOOTLOAD_STATE_DELAY,
  BOOTLOAD_STATE_DISCOVER_SERVER,
  BOOTLOAD_STATE_GET_SERVER_EUI,
  BOOTLOAD_STATE_OBTAIN_LINK_KEY,
  BOOTLOAD_STATE_QUERY_NEXT_IMAGE,
  BOOTLOAD_STATE_DOWNLOAD,
  BOOTLOAD_STATE_VERIFY_IMAGE,
  BOOTLOAD_STATE_WAITING_FOR_UPGRADE_MESSAGE,
  BOOTLOAD_STATE_COUNTDOWN_TO_UPGRADE,
  BOOTLOAD_STATE_UPGRADE_VIA_OUT_OF_BAND,
};
typedef uint8_t BootloadState;

static const char * bootloadStateNames[] = {
  "None",
  "Random Delay before start",
  "Discovering OTA Server",
  "Get OTA Server EUI",
  "Obtain link key",
  "Querying Next Image",
  "Downloading Image",
  "Verifying Image",
  "Waiting for Upgrade message",
  "Countdown to Upgrade",
  "Waiting to upgrade via out-of-band mechanism",
};

// This relates the bootload state above to the status that is externally
// reported via the attribute.
static const uint8_t bootloadStateToExternalState[] = {
  OTA_UPGRADE_STATUS_NORMAL,
  OTA_UPGRADE_STATUS_NORMAL,
  OTA_UPGRADE_STATUS_NORMAL,
  OTA_UPGRADE_STATUS_NORMAL,
  OTA_UPGRADE_STATUS_NORMAL,
  OTA_UPGRADE_STATUS_NORMAL,
  OTA_UPGRADE_STATUS_DOWNLOAD_IN_PROGRESS,
  OTA_UPGRADE_STATUS_DOWNLOAD_COMPLETE,
  OTA_UPGRADE_STATUS_WAIT,
  OTA_UPGRADE_STATUS_COUNTDOWN,
  OTA_UPGRADE_STATUS_WAIT_TO_UPGRADE_VIA_OUT_OF_BAND,
};

#define UNDEFINED_ENDPOINT 0xFF

static BootloadState currentBootloadState = BOOTLOAD_STATE_NONE;

static uint8_t myEndpoint = UNDEFINED_ENDPOINT;
static uint8_t serverEndpoint = UNDEFINED_ENDPOINT;
static sl_802154_short_addr_t serverNodeId = SL_ZIGBEE_UNKNOWN_NODE_ID;
#ifdef ADAPTIV_LIGHT
static bool discoverBusy = false;

#endif // ADAPTIV_LIGHT
static uint8_t errors = 0;
static uint32_t totalImageSize = 0;
static sl_zigbee_af_ota_image_id_t currentDownloadFile;
static uint16_t hardwareVersion;
#ifndef ADAPTIV_LIGHT
static bool discoverBusy = false;
#endif // ADAPTIV_LIGHT

#define WAIT_FOR_UPGRADE_MESSAGE 0xFFFFFFFF

#define ZCL_COMMAND_ID_INDEX 2

#define IMAGE_NOTIFY_NO_PAYLOAD              0
#define IMAGE_NOTIFY_MANUFACTURER_ONLY_TYPE  1
#define IMAGE_NOTIFY_MFG_AND_IMAGE_TYPE      2
#define IMAGE_NOTIFY_FULL_VERSION_TYPE       3
#define IMAGE_NOTIFY_LAST_VALID_TYPE         IMAGE_NOTIFY_FULL_VERSION_TYPE

// These lengths correspond to the #defines above.
static const uint8_t imageNotifyPayloadLengths[] = {
  (SL_ZIGBEE_AF_ZCL_OVERHEAD + 2),  // Payload and Jitter only.
  (SL_ZIGBEE_AF_ZCL_OVERHEAD + 4),  // and MFG ID
  (SL_ZIGBEE_AF_ZCL_OVERHEAD + 6),  // and Image Type ID
  (SL_ZIGBEE_AF_ZCL_OVERHEAD + 10), // and Version
};

// Values per the spec.
#define IMAGE_BLOCK_RESPONSE_SUCCESS_MIN_LENGTH      (SL_ZIGBEE_AF_ZCL_OVERHEAD + 14)
#define UPGRADE_END_RESPONSE_MIN_LENGTH              (SL_ZIGBEE_AF_ZCL_OVERHEAD + 16)
#define QUERY_NEXT_IMAGE_SUCCESS_RESPONSE_MIN_LENGTH (SL_ZIGBEE_AF_ZCL_OVERHEAD + 13)

static bool waitingForResponse = false;
static uint32_t nextEventTimer;

#define WAITING_FOR_MESSAGE      true
#define NO_MESSAGE_RESPONSE_WAIT false

// Maximum amount of data that the client is willing to accept in one packet
// The server can always give us less data (sizing the response based on its
// send parameters, eg. source routing).  But it can't give us more.
// Since no
#define MAX_CLIENT_DATA_SIZE      63   // in bytes

// We only support the Zigbbe Pro stack version.
#define STACK_VERSION ZIGBEE_PRO_STACK_VERSION

// Handy defines to make the code more readable.
#define TIMEOUT_REACHED  true
#define START_NEW_TIMER  false

// queryNextImage() defines
typedef enum {
  DELAY_BEFORE_SEND_QUERY = 0,
  SEND_QUERY_NOW = 1,
} sli_zigbee_send_next_query_state_t;

// This defines how long to wait for a message response before considering it
// an error.  It also defines how long a sleepy stays awake waiting for
// a message.
#if SL_ZIGBEE_AF_DISCOVERY_TIMEOUT_QS > (2 * 4)
#define MESSAGE_TIMEOUT_MS ((SL_ZIGBEE_AF_DISCOVERY_TIMEOUT_QS * (MILLISECOND_TICKS_PER_SECOND / 4)) + 1000)
#else
#define MESSAGE_TIMEOUT_MS 3000L
#endif

#define IMAGE_BLOCK_ABORT_LENGTH                   (SL_ZIGBEE_AF_ZCL_OVERHEAD + 1)
#define IMAGE_BLOCK_RESPONSE_SUCCESS_MIN_LENGTH    (SL_ZIGBEE_AF_ZCL_OVERHEAD + 14)

// This is the length WITHOUT the Minimum Block Request Period
#define IMAGE_BLOCK_RESPONSE_WAIT_FOR_DATA_LENGTH_MIN  (SL_ZIGBEE_AF_ZCL_OVERHEAD + 8)

#define IMAGE_BLOCK_RESPONSE_WAIT_FOR_DATA_MIN_BLOCK_RESPONSE_LENGTH \
  (IMAGE_BLOCK_RESPONSE_WAIT_FOR_DATA_LENGTH_MIN + 2)

// Maximum wait time that the client would wait to retrive data or to be
// upgraded. If the server is not ready for the operation, it should tell the
// client to wait (again).  But the client would only wait up to the value
// defined below.  Regarding upgrading, current OTA spec recommends that the
// client should query the server every 60 mins even though it is told to wait
// longer.
#define TIMEOUT_MAX_WAIT_TIME_MS   (60 * MINUTES_IN_MS)

// If the server sent us an invalid delay time for the an image block
// download, this is how long we will delay before getting the
// next block.
#define CALCULATE_TIME_ERROR_IMAGE_BLOCK_DELAY_MS (5 * MINUTES_IN_MS)

// If the server sent us an invalid delay time for the upgrade end response,
// we use this value for the next request.
#define CALCULATE_TIME_ERROR_UPGRADE_END_RESPONSE_DELAY_MS (1 * HOURS_IN_MS)

// When the server asks us to wait indefinitely to apply an upgrade,
// we will ask them again in this much time.
#define WAIT_FOR_UPGRADE_DELAY_MS (1 * HOURS_IN_MS)

// When the Bootloading cluster's activation policy is set to activate via out-
// of-band means only, this is the amount of time we wait for the out-of-band
// action to happen before we complain
#define WAIT_FOR_OUT_OF_BAND_ACTIVATION_MS  (1 * MINUTES_IN_MS)

// How often a print is done indicating client download progress.
// e.g. "Download 5% complete"
#define DOWNLOAD_PERCENTAGE_UPDATE_RATE 5

#define MESSAGE_TIMEOUT_BACKOFF_MS (2 * SECONDS_IN_MS)

// Even when we are told to upgrade immediately, we want to insure there
// is a chance for the APS retries and ZCL response to get back to their
// senders.
#define IMMEDIATE_UPGRADE_DELAY_MS (3 * SECONDS_IN_MS)

#if defined(USE_PAGE_REQUEST)
  #define USE_PAGE_REQUEST_DEFAULT true
#else
  #define USE_PAGE_REQUEST_DEFAULT false
#endif

// HA 1.2 feature
// Updated in ZSE 1.2b to be in seconds rather than milliseconds
// The unit of this variable is dictated by MIN_BLOCK_PERIOD_UNITS
static uint16_t minBlockRequestPeriod;

// This is not a CONST because even if the client supports page request,
// the server may not.  So we will dynamically turn off sending page requests
// when it is enabled and the server doesn't support it.
static bool usePageRequest = USE_PAGE_REQUEST_DEFAULT;

typedef enum {
  NO_CUSTOM_VERIFY,
  NEW_CUSTOM_VERIFY,
  CUSTOM_VERIFY_IN_PROGRESS,
} sli_zigbee_custom_verify_status_t;
static sli_zigbee_custom_verify_status_t customVerifyStatus = NO_CUSTOM_VERIFY;

// TODO: need to gate this when we're better equipped to do so
// with the generated CLI
//#if defined(SL_ZIGBEE_TEST)
// If set to 100, will not stop download.
uint8_t sli_zigbee_af_ota_client_stop_download_percentage = 100;
//#endif

// The spec says pick a random number up to 5 minutes.  We limit
// ourselves to 4.25 minutes to make it easier to mask out the upper
// bits and limit the number retrieved from sl_zigbee_get_pseudo_random_number()
#define MAXIMUM_RANDOM_DELAY_SECONDS_MASK 0x00FF

typedef enum {
  SERVER_ACTIVATION,      // (D) The server can tell us to activate new image
  OUT_OF_BAND_ACTIVATION, // Image activation allowed only by out-of-band method
} sli_zigbee_upgrade_activation_policy_t;

typedef enum {
  UPGRADE_AFTER_TIMEOUT,    // (D) Activate the image after timeout
  NO_UPGRADE_AFTER_TIMEOUT, // Don't activate after timeout
} sli_zigbee_upgrade_timeout_policy_t;

// The Minimum Block Period attribute's unit has gone from milliseconds to
// seconds and back to milliseconds. While the timelines would suggest that
// SE1.2b uses seconds and everything else uses milliseconds, the workgroup has
// determined that the OTA ClusterRevision determines if the client is using
// milliseconds or seconds (revision 2 for seconds, 1 and 3 for milliseconds)

// NOTE: clients who desire to treat the field as seconds should set the
// appropriate OTA client cluster revision when configuring the application
typedef enum {
  DISABLE_FEATURE = 0,
  MILLISECONDS    = 1,              // (D)
  SECONDS         = SECONDS_IN_MS,
} sli_zigbee_minimum_block_period_unit_t;

#if (SL_ZIGBEE_TEST_BLOCK_PERIOD_IN_SECONDS == 1)
  #undef SL_ZIGBEE_AF_PLUGIN_OTA_CLIENT_MIN_BLOCK_PERIOD_UNITS
  #define SL_ZIGBEE_AF_PLUGIN_OTA_CLIENT_MIN_BLOCK_PERIOD_UNITS SECONDS
#endif // SL_ZIGBEE_TEST_BLOCK_PERIOD_IN_SECONDS

#if defined(SL_ZIGBEE_AF_PLUGIN_OTA_CLIENT_MIN_BLOCK_PERIOD_UNITS)
  #define MIN_BLOCK_PERIOD_UNITS SL_ZIGBEE_AF_PLUGIN_OTA_CLIENT_MIN_BLOCK_PERIOD_UNITS
#else
  #define MIN_BLOCK_PERIOD_UNITS MILLISECONDS
#endif

#if defined(SL_ZIGBEE_TEST_OTA_CLIENT_IGNORE_NON_TRUST_CENTERS) \
  || defined(IGNORE_NON_TRUST_CENTER)
static bool ignoreNonTrustCenter = true;
#else
static bool ignoreNonTrustCenter = false;
#endif

static bool disableOtaDowngrades = false;

//------------------------------------------------------------------------------
// Forward Declarations

static void recordUpgradeStatus(BootloadState state);
static void putImageInfoInMessage(void);
static void startServerDiscovery(void);
static void euiLookupErrorOccurred(void);
static void euiLookup(void);
static void queryNextImage(sli_zigbee_send_next_query_state_t nextQuery,
                           bool queryErrorOccurred);
static void continueImageDownload(void);
static void continueImageVerification(sl_zigbee_af_image_verify_status_t status);
static void askServerToRunUpgrade(bool timeout);
static void runUpgrade(void);
static uint32_t updateCurrentOffset(uint32_t currentOffset);
static void updateDownloadFileVersion(uint32_t version);
static bool downloadAndVerifyFinish(sl_zigbee_af_ota_download_result_t result);
static void determineNextState(void);
static sl_zigbee_af_status_t imageNotifyParse(bool broadcast,
                                              uint8_t* buffer,
                                              uint8_t index,
                                              uint8_t length);
#ifdef ADAPTIV_LIGHT
// A broadcast Image Notify reaches every device at the same moment.  To avoid
// flooding the network:
//  - The payload (mfg ID / image type / version / query jitter) is checked
//    before anything is sent, so devices the image isn't for stay quiet.
//  - The sender of a matching Image Notify is adopted as the OTA server, so
//    no broadcast Match Descriptor discovery is needed.
//  - The first transmission that follows (IEEE address request and/or
//    Query Next Image request) is spread out with a random delay.
#define ADAPTIV_NOTIFY_QUERY_DELAY_MAX_S  120   // 1-120 s before first request
static uint16_t adaptivRandomDelaySeconds(uint16_t maxSeconds);
static void adaptivAdoptNotifyServer(sl_802154_short_addr_t nodeId,
                                     uint8_t endpoint,
                                     bool delay);
static bool adaptivBroadcastImageNotifyAccepted(uint8_t* buffer,
                                                uint8_t index,
                                                uint8_t length);
// Set while the GET_SERVER_EUI state is waiting out the random delay before
// the server EUI lookup (rather than waiting for an IEEE address response).
static bool adaptivEuiLookupPending = false;
// Set while a Query Next Image request is waiting out the random delay after
// a broadcast Image Notify.  Further notifies don't reschedule it.
static bool adaptivDelayedQueryPending = false;
#endif // ADAPTIV_LIGHT
static sl_zigbee_af_status_t queryNextImageResponseParse(uint8_t* buffer,
                                                         uint8_t index,
                                                         uint8_t length);
static sl_zigbee_af_status_t imageBlockResponseParse(uint8_t* buffer,
                                                     uint8_t index,
                                                     uint8_t length);
static sl_zigbee_af_status_t upgradeEndResponseParse(uint8_t status,
                                                     uint8_t* buffer,
                                                     uint8_t length);
static bool calculateTimer(uint32_t currentTime,
                           uint32_t targetTime,
                           uint32_t* returnTime);

static sli_zigbee_upgrade_activation_policy_t getUpgradeActivationPolicy();
static sli_zigbee_upgrade_timeout_policy_t getUpgradeTimeoutPolicy();

static sli_zigbee_upgrade_activation_policy_t getUpgradeActivationPolicy();
static sli_zigbee_upgrade_timeout_policy_t getUpgradeTimeoutPolicy();
static void sendMessage(uint8_t cmdId,
                        uint8_t upgradeEndStatus,
                        uint32_t timer);
static void updateDownloadedZigbeeStackVersionAttribute(void);
static void updateImageTypeIdAttribute(uint16_t imageTypeId);

//------------------------------------------------------------------------------

static void updateCurrentImageAttributes(sl_zigbee_af_ota_image_id_t* imageId)
{
#if defined(ZCL_USING_OTA_BOOTLOAD_CLUSTER_MANUFACTURER_ID_ATTRIBUTE)
  (void) sl_zigbee_af_write_attribute(myEndpoint,
                                      ZCL_OTA_BOOTLOAD_CLUSTER_ID,
                                      ZCL_MANUFACTURER_ID_ATTRIBUTE_ID,
                                      CLUSTER_MASK_CLIENT,
                                      (uint8_t*)&(imageId->manufacturerId),
                                      ZCL_INT16U_ATTRIBUTE_TYPE);
#endif

#if defined(ZCL_USING_OTA_BOOTLOAD_CLUSTER_IMAGE_TYPE_ID_ATTRIBUTE)
  (void) sl_zigbee_af_write_attribute(myEndpoint,
                                      ZCL_OTA_BOOTLOAD_CLUSTER_ID,
                                      ZCL_IMAGE_TYPE_ID_ATTRIBUTE_ID,
                                      CLUSTER_MASK_CLIENT,
                                      (uint8_t*)&(imageId->imageTypeId),
                                      ZCL_INT16U_ATTRIBUTE_TYPE);
#endif

#if defined(ZCL_USING_OTA_BOOTLOAD_CLUSTER_CURRENT_FILE_VERSION_ATTRIBUTE)
  (void) sl_zigbee_af_write_attribute(myEndpoint,
                                      ZCL_OTA_BOOTLOAD_CLUSTER_ID,
                                      ZCL_CURRENT_FILE_VERSION_ATTRIBUTE_ID,
                                      CLUSTER_MASK_CLIENT,
                                      (uint8_t*)&(imageId->firmwareVersion),
                                      ZCL_INT32U_ATTRIBUTE_TYPE);
#endif
}

static void updateMinBlockRequestPeriodAttribute(uint16_t value)
{
  minBlockRequestPeriod = value;

#if defined(ZCL_USING_OTA_BOOTLOAD_CLUSTER_MINIMUM_BLOCK_REQUEST_PERIOD_ATTRIBUTE)
  {
    (void) sl_zigbee_af_write_attribute(myEndpoint,
                                        ZCL_OTA_BOOTLOAD_CLUSTER_ID,
                                        ZCL_MINIMUM_BLOCK_REQUEST_PERIOD_ATTRIBUTE_ID,
                                        CLUSTER_MASK_CLIENT,
                                        (uint8_t*)&minBlockRequestPeriod,
                                        ZCL_INT16U_ATTRIBUTE_TYPE);
  }
#endif
}

void sl_zigbee_af_ota_bootload_cluster_client_init_cb(uint8_t endpoint)
{
  if (myEndpoint != UNDEFINED_ENDPOINT) {
    // We have already been initialized
    return;
  }
  myEndpoint = endpoint;
  sl_zigbee_af_ota_storage_init_cb();

#if defined(ZCL_USING_OTA_BOOTLOAD_CLUSTER_CURRENT_ZIGBEE_STACK_VERSION_ATTRIBUTE)
  {
    uint16_t currentZigbeeStackVersion = ZIGBEE_PRO_STACK_VERSION;
    (void) sl_zigbee_af_write_attribute(myEndpoint,
                                        ZCL_OTA_BOOTLOAD_CLUSTER_ID,
                                        ZCL_CURRENT_ZIGBEE_STACK_VERSION_ATTRIBUTE_ID,
                                        CLUSTER_MASK_CLIENT,
                                        (uint8_t*)&currentZigbeeStackVersion,
                                        ZCL_INT16U_ATTRIBUTE_TYPE);
  }
#endif

  // Assume we can download as fast as we want until told otherwise by server.
  updateMinBlockRequestPeriodAttribute(0); // minBlockRequestPeriod.

#if defined(USE_IMAGE_STAMP)
  {
    // Unfortunately the AAT data struct is declared const,
    // so we must copy out the image stamp to satisfy the compiler.
    uint8_t data[IMAGE_STAMP_SIZE];
    memmove(data, halAppAddressTable.imageStamp, IMAGE_STAMP_SIZE);
    (void) sl_zigbee_af_write_attribute(myEndpoint,
                                        ZCL_OTA_BOOTLOAD_CLUSTER_ID,
                                        ZCL_IMAGE_STAMP_ATTRIBUTE_ID,
                                        CLUSTER_MASK_CLIENT,
                                        data,
                                        ZCL_INT32U_ATTRIBUTE_TYPE);
  }
#endif

  {
    sl_zigbee_af_ota_image_id_t id;
    uint16_t hwVer;
    sl_zigbee_af_ota_client_version_info_cb(&id,
                                            &hwVer);
    id.imageTypeId = 0xFFFF;
    updateCurrentImageAttributes(&id);
  }

  updateDownloadedZigbeeStackVersionAttribute();
}

// Returns whether or not a timer has been set.  For timer = 0, will return false
static bool setTimer(uint32_t timeMs)
{
  uint32_t timer;

  // When waiting for page request replies I want to use the timer that is defined
  // in App. Builder and passed through to here since I am expecting multiple
  // messages coming back from the server.
  if (waitingForResponse
      && sli_zigbee_af_get_current_page_request_status() != EM_AF_WAITING_PAGE_REQUEST_REPLIES) {
    timer = MESSAGE_TIMEOUT_MS;
    nextEventTimer = timeMs;
  } else {
    timer = timeMs;
    nextEventTimer = 0;
  }

  // A timer set at 0 means we are not counting down to some event.
  // We may still be in an active state of waiting, but are waiting
  // for an event to fire rather than a timer to expire.  For example, service
  // discovery will generate a callback when it is complete.  No need for
  // keeping track of time here as well.
  if (timer != 0) {
    //    otaPrintln("Setting timer: 0x%08X ms", timer);
    sl_zigbee_af_event_poll_control_t pollControl = SL_ZIGBEE_AF_SHORT_POLL;
    sl_zigbee_af_event_sleep_control_t sleepControl = SL_ZIGBEE_AF_OK_TO_SLEEP;
    if (currentBootloadState == BOOTLOAD_STATE_VERIFY_IMAGE) {
      sleepControl = SL_ZIGBEE_AF_STAY_AWAKE;
    } else if (!waitingForResponse
               && (sli_zigbee_af_get_current_page_request_status()
                   == EM_AF_NO_PAGE_REQUEST)) {
      pollControl = SL_ZIGBEE_AF_LONG_POLL;
    }
    sl_zigbee_zcl_schedule_client_tick_extended(myEndpoint,
                                                ZCL_OTA_BOOTLOAD_CLUSTER_ID,
                                                timer,
                                                pollControl,
                                                sleepControl);
  }
#ifdef OTA_DIAG
  if ((currentBootloadState == BOOTLOAD_STATE_DOWNLOAD) && !waitingForResponse) {
    ota_diag_timer_set(otaDiagNow(), timer);
  }
#endif
  return (timer != 0);
}

void sl_zigbee_af_ota_client_stack_status_cb(sl_status_t status)
{
#if defined(AUTO_START)
  uint16_t randomDelaySeconds;
#ifdef ADAPTIV_LIGHT
  sl_zigbee_app_debug_println("sl_zigbee_af_ota_client_stack_status_cb");
#endif // ADAPTIV_LIGHT
  if (status != SL_STATUS_NETWORK_UP
      || currentBootloadState != BOOTLOAD_STATE_NONE) {
#ifdef ADAPTIV_LIGHT
      sl_zigbee_app_debug_println("ota fail 0x%X", status);
#endif // ADAPTIV_LIGHT
    return;
  }
#ifdef ADAPTIV_LIGHT
  if(eDAINTREE_NWK == get_present_network())
  {
     randomDelaySeconds = (sl_zigbee_get_pseudo_random_number()
#else  // ADAPTIV_LIGHT
  randomDelaySeconds = (sl_zigbee_get_pseudo_random_number()
#endif // ADAPTIV_LIGHT
                        & MAXIMUM_RANDOM_DELAY_SECONDS_MASK);
#ifdef ADAPTIV_LIGHT
  }
  else
  {
      // First server search: random over the whole discovery period, so lights
      // powered up together (e.g. global auto commissioning) don't all search
      // at once.  Later searches repeat every discovery period from this one,
      // so they stay spread out.
#if ((SL_ZIGBEE_AF_OTA_SERVER_DISCOVERY_DELAY_MS / 1000UL) > 0xFFFFUL)
#error "OTA server discovery delay too long for randomDelaySeconds (uint16_t)"
#endif
      randomDelaySeconds = (uint16_t)get_random_number(SL_ZIGBEE_AF_OTA_SERVER_DISCOVERY_DELAY_MS / 1000UL,
                                                       15UL*60UL);  // 15 min - discovery period
  }
#endif // ADAPTIV_LIGHT
  // EMAPPFWKV2-1516: make sure we don't have a delay time of 0 seconds.
  if (randomDelaySeconds == 0) {
    randomDelaySeconds = 1;
  }
  recordUpgradeStatus(BOOTLOAD_STATE_DELAY);
#ifdef ADAPTIV_LIGHT
  sl_zigbee_app_debug_println("Delaying %d seconds before starting OTA client", randomDelaySeconds);
#else  // ADAPTIV_LIGHT
  otaPrintln("Delaying %d seconds before starting OTA client", randomDelaySeconds);
#endif // ADAPTIV_LIGHT
  // the setTimer(uint32_t) function wants milliseconds
  setTimer(randomDelaySeconds * MILLISECOND_TICKS_PER_SECOND);
#endif // AUTO_START
}

static void otaClientTick(void)
{
  bool errorOccurred = false;
  // Getting here means either we timed out our last operation,
  // or we need to kick off a periodic event.

#ifdef OTA_DIAG
  if (currentBootloadState == BOOTLOAD_STATE_DOWNLOAD) {
    if (waitingForResponse) {
      ota_diag_response_timeout();
    } else {
      ota_diag_timer_fired(otaDiagNow());
    }
  }
#endif
  sli_zigbee_af_page_request_timer_expired();

  if (waitingForResponse) {
    otaPrintln("Timeout waiting for message.");
    errorOccurred = true;
    errors++;
    waitingForResponse = false;

    if (currentBootloadState == BOOTLOAD_STATE_DOWNLOAD) {
      // Especially important if the download delay is 0, we want
      // to backoff a little and make sure we don't continue to
      // blast the server with requests.
      setTimer((nextEventTimer > MESSAGE_TIMEOUT_BACKOFF_MS)
               ? nextEventTimer
               : MESSAGE_TIMEOUT_BACKOFF_MS);
      return;
    }
  }

  switch (currentBootloadState) {
    case BOOTLOAD_STATE_DELAY:
      sl_zigbee_af_ota_client_start_cb();
      break;
    case BOOTLOAD_STATE_DISCOVER_SERVER:
      startServerDiscovery();
      break;
    case BOOTLOAD_STATE_GET_SERVER_EUI:
#ifdef ADAPTIV_LIGHT
      if (adaptivEuiLookupPending) {
        // Random delay after adopting the Image Notify sender has expired.
        adaptivEuiLookupPending = false;
        euiLookup();
        break;
      }
#endif // ADAPTIV_LIGHT
      euiLookupErrorOccurred();
      break;
    case BOOTLOAD_STATE_QUERY_NEXT_IMAGE:
      queryNextImage(SEND_QUERY_NOW,
                     errorOccurred);
      break;
    case BOOTLOAD_STATE_DOWNLOAD:
      continueImageDownload();
      break;
    case BOOTLOAD_STATE_VERIFY_IMAGE:
      continueImageVerification(SL_ZIGBEE_AF_IMAGE_VERIFY_IN_PROGRESS);
      break;
    case BOOTLOAD_STATE_WAITING_FOR_UPGRADE_MESSAGE:
      askServerToRunUpgrade(TIMEOUT_REACHED);
      break;
    case BOOTLOAD_STATE_COUNTDOWN_TO_UPGRADE:
      runUpgrade();
    case BOOTLOAD_STATE_UPGRADE_VIA_OUT_OF_BAND:
    // Does nothing right now after timeout
    default:
      // Do nothing.  Invalid state
      break;
  }
}

void sl_zigbee_af_ota_storage_simple_eeprom_erase_complete_cb(bool success)
{
  if (!success) {
    downloadAndVerifyFinish(SL_ZIGBEE_AF_OTA_ERASE_FAILED);
  } else if (currentBootloadState == BOOTLOAD_STATE_DOWNLOAD) {
    // If an erase was triggered for some other reason besides preparing
    // to start a download, we don't want to trigger the OTA client state
    // machine.
    otaClientTick();
  }
  updateDownloadedZigbeeStackVersionAttribute();
}

void sl_zigbee_af_ota_bootload_cluster_client_tick_cb(uint8_t endpoint)
{
  // Since there is only one instance of the OTA bootload cluster allowed,
  // we don't care about the endpoint value.
  otaClientTick();
}

static void restartServerDiscoveryAfterDelay(void)
{
  setTimer(SL_ZIGBEE_AF_OTA_SERVER_DISCOVERY_DELAY_MS);
  recordUpgradeStatus(BOOTLOAD_STATE_DISCOVER_SERVER);
}

#if defined(SL_ZIGBEE_AF_HAS_SECURITY_PROFILE_SE)
static void otaClientPartnerLinkKeyCallback(bool success)
{
  if (success) {
    determineNextState();
    return;
  }

  restartServerDiscoveryAfterDelay();
}
#endif

static void getPartnerLinkKey(void)
{
#if defined(SL_ZIGBEE_AF_HAS_SECURITY_PROFILE_SE)
  sl_802154_long_addr_t serverEui64;
  uint8_t i;

  if (!sl_zigbee_af_is_current_security_profile_smart_energy()
      || serverNodeId == SL_ZIGBEE_TRUST_CENTER_NODE_ID) {
    goto partnerLinkKeyDone;
  }

  sl_zigbee_af_read_client_attribute(myEndpoint,
                                     ZCL_OTA_BOOTLOAD_CLUSTER_ID,
                                     ZCL_UPGRADE_SERVER_ID_ATTRIBUTE_ID,
                                     serverEui64,
                                     EUI64_SIZE);

  for (i = 0; i < sl_zigbee_af_get_key_table_size(); i++) {
    sl_zigbee_sec_man_aps_key_metadata_t key_info;
    sl_zigbee_sec_man_context_t context;
    sl_zigbee_sec_man_init_context(&context);
    context.core_key_type = SL_ZB_SEC_MAN_KEY_TYPE_APP_LINK;
    context.flags |= ZB_SEC_MAN_FLAG_KEY_INDEX_IS_VALID;
    context.key_index = i;

    if (SL_STATUS_OK == sl_zigbee_sec_man_get_aps_key_info(&context, &key_info)
        && 0 == memcmp(context.eui64, serverEui64, EUI64_SIZE)) {
      goto partnerLinkKeyDone;
    }
  }

  // Spec is not clear whether the actual key establishment endpoint
  // needs to be used, so we just use 1.
  if (SL_STATUS_OK
      == sl_zigbee_af_initiate_partner_link_key_exchange(serverNodeId,
                                                         1,
                                                         otaClientPartnerLinkKeyCallback)) {
    return;
  }

  // If we fail to initiate partner link key, it could be because
  // we don't have any link key spots or the server is no longer online.
  // We just retry the entire operation again.
  restartServerDiscoveryAfterDelay();
  return;

  partnerLinkKeyDone:
#endif

  determineNextState();
  return;
}

static uint32_t getCurrentOffset(void)
{
  uint32_t offset;
  uint8_t dataType = ZCL_INT32U_ATTRIBUTE_TYPE;
  sl_zigbee_af_read_attribute(myEndpoint,
                              ZCL_OTA_BOOTLOAD_CLUSTER_ID,
                              ZCL_FILE_OFFSET_ATTRIBUTE_ID,
                              CLUSTER_MASK_CLIENT,
                              (uint8_t*)&offset,
                              4,
                              &dataType);
  return offset;
}

static uint32_t updateCurrentOffset(uint32_t currentOffset)
{
  (void) sl_zigbee_af_write_attribute(myEndpoint,
                                      ZCL_OTA_BOOTLOAD_CLUSTER_ID,
                                      ZCL_FILE_OFFSET_ATTRIBUTE_ID,
                                      CLUSTER_MASK_CLIENT,
                                      (uint8_t*)&currentOffset,
                                      ZCL_INT32U_ATTRIBUTE_TYPE);
  return currentOffset;
}

static void updateDownloadFileVersion(uint32_t version)
{
#if defined(ZCL_USING_OTA_BOOTLOAD_CLUSTER_DOWNLOADED_FILE_VERSION_ATTRIBUTE)
  (void) sl_zigbee_af_write_attribute(myEndpoint,
                                      ZCL_OTA_BOOTLOAD_CLUSTER_ID,
                                      ZCL_DOWNLOADED_FILE_VERSION_ATTRIBUTE_ID,
                                      CLUSTER_MASK_CLIENT,
                                      (uint8_t*)(&version),
                                      ZCL_INT32U_ATTRIBUTE_TYPE);
#endif
  currentDownloadFile.firmwareVersion = version;
}

// It is expected this is called when registration has successfully
// completed.
void sl_zigbee_af_ota_client_start_cb(void)
{
  // If we are already delaying we allow jumping immediately
  // to discovery and skipping the delay.  This benefits the
  // CLI as well as applications that might expect behavior
  // as in previous releases where discovery started as soon
  // as this API is called.
  if (currentBootloadState == BOOTLOAD_STATE_NONE
      || currentBootloadState == BOOTLOAD_STATE_DELAY
      || currentBootloadState == BOOTLOAD_STATE_DISCOVER_SERVER) {
    startServerDiscovery();
  }
}

void sli_zigbee_af_ota_client_stop(void)
{
  downloadAndVerifyFinish(SL_ZIGBEE_AF_OTA_CLIENT_ABORTED);
  recordUpgradeStatus(BOOTLOAD_STATE_NONE);
  waitingForResponse = false;
  discoverBusy = false;
#ifdef ADAPTIV_LIGHT
  adaptivEuiLookupPending = false;
  adaptivDelayedQueryPending = false;
#endif // ADAPTIV_LIGHT
  sl_zigbee_zcl_deactivate_client_tick(myEndpoint, ZCL_OTA_BOOTLOAD_CLUSTER_ID);
}

void sli_zigbee_af_ota_client_print_state(SL_CLI_COMMAND_ARG)
{
  otaPrintln(" State:   %s",
             bootloadStateNames[currentBootloadState]);
  otaPrintln(" Waiting for response: %s",
             (waitingForResponse ? "yes" : "no"));
  if (waitingForResponse) {
    otaPrintln(" Next Event Timer: %d ms", nextEventTimer);
  }
  otaPrintln(" Current Download Offset: 0x%08X (%d%%)",
             getCurrentOffset(),
             sli_zigbee_af_calculate_percentage(getCurrentOffset(),
                                                totalImageSize));
}

static void recordServerEuiAndGoToNextState(sl_802154_long_addr_t eui64)
{
  (void) sl_zigbee_af_write_attribute(myEndpoint,
                                      ZCL_OTA_BOOTLOAD_CLUSTER_ID,
                                      ZCL_UPGRADE_SERVER_ID_ATTRIBUTE_ID,
                                      CLUSTER_MASK_CLIENT,
                                      eui64,
                                      ZCL_IEEE_ADDRESS_ATTRIBUTE_TYPE);
  otaPrintln("OTA Cluster: setting IEEE address of OTA cluster");
  getPartnerLinkKey();;
}

void sli_zigbee_af_ota_client_service_discovery_callback(const sl_zigbee_af_service_discovery_result_t *result)
{
  // We only look at the first result.  How multiple OTA servers are handled
  // has not been spelled out by the spec yet, but the spec does say to just
  // latch onto the first one, so we do that.
  const sl_zigbee_af_endpoint_list_t* epList =
    (const sl_zigbee_af_endpoint_list_t*)result->responseData;

  waitingForResponse = false;

  if (result->status != SL_ZIGBEE_AF_BROADCAST_SERVICE_DISCOVERY_RESPONSE_RECEIVED) {
    //Consider Discovery Done on anything but Broadcast reply (Will end after timer)
    discoverBusy = false;
    otaPrintln("OTA Service Discovery unblocked");
  }

  // Since the OTA cluster only uses broadcast discoveries for Match descriptor
  // and Unicast discoveries for the IEEE, we can differentiate the request
  // type based on the result.

  if (result->status == SL_ZIGBEE_AF_BROADCAST_SERVICE_DISCOVERY_COMPLETE) {
    if (serverEndpoint == UNDEFINED_ENDPOINT) {
      // We did not find an OTA server yet, so wait a while before trying
      // again.  Hopefully one will appear on the network later.
      restartServerDiscoveryAfterDelay();
    } else if ( currentBootloadState <= BOOTLOAD_STATE_GET_SERVER_EUI) {
      euiLookup();
    }
    return;
  } else if (result->status
             == SL_ZIGBEE_AF_BROADCAST_SERVICE_DISCOVERY_RESPONSE_RECEIVED) {
    // Per note above, we only care about the first responding server, so
    // only save the responder info if we don't already have a server endpoint.
    if (epList->count > 0 && serverEndpoint == UNDEFINED_ENDPOINT) {
#if (defined IGNORE_LOOPBACK_SERVER)
      // The client is being told to ignore OTA server endpoints on the local
      // node so the "first" responder is really the first _remote_ server.
      if (result->matchAddress == sl_zigbee_af_get_node_id()) {
        otaPrintln("Ignoring server from loopback address");
        return;
      }
#endif // IGNORE_LOOPBACK_SERVER
      if (ignoreNonTrustCenter && result->matchAddress != 0x0000) {
        otaPrintln("Ignoring 0x%04X OTA server in search of TC",
                   result->matchAddress);
        return;
      }
      serverEndpoint = epList->list[0];
      serverNodeId = result->matchAddress;
      otaPrintln("Setting OTA Server to 0x%04X", serverNodeId);
    }
  } else if (result->status
             == SL_ZIGBEE_AF_UNICAST_SERVICE_DISCOVERY_COMPLETE_WITH_RESPONSE) {
    // Assumed IEEE address request
    sl_802154_long_addr_t eui64;
    memmove(eui64, result->responseData, EUI64_SIZE);
    recordServerEuiAndGoToNextState(eui64);
  } else { // Assume Unicast timeout of IEEE address request
    euiLookupErrorOccurred();
  }
}

static void startServerDiscovery(void)
{
  sl_status_t status;
  uint8_t index;

#ifdef ADAPTIV_LIGHT
  otaPrintln("startServerDiscovery");
#endif // ADAPTIV_LIGHT
  if (discoverBusy) {
    otaPrintln("OTA Service discovery prevented - another is already in progress");
    return;
  }
  recordUpgradeStatus(BOOTLOAD_STATE_DISCOVER_SERVER);
  serverEndpoint = UNDEFINED_ENDPOINT;

  // Figure out the right app profile ID based on the endpoint descriptor
  index = sl_zigbee_af_index_from_endpoint(myEndpoint);
  if (0xFF == index || (index >= MAX_ENDPOINT_COUNT)) {
    otaPrintln("Invalid EP %d when trying to send OTA message.", myEndpoint);
    return;
  }

  status =
    sl_zigbee_af_find_devices_by_profile_and_cluster(
      SL_ZIGBEE_RX_ON_WHEN_IDLE_BROADCAST_ADDRESS,
      sl_zigbee_af_profile_id_from_index(index),
      ZCL_OTA_BOOTLOAD_CLUSTER_ID,
      SL_ZIGBEE_AF_SERVER_CLUSTER_DISCOVERY,
      sli_zigbee_af_ota_client_service_discovery_callback);

  if (status != SL_STATUS_OK) {
    otaPrintln("Failed to initiate service discovery.");
    waitingForResponse = false;
  } else {
    discoverBusy = true;
    otaPrintln("OTA Service Discovery in progress");
    waitingForResponse = true;
  }

  errors = 0;
  setTimer(SL_ZIGBEE_AF_OTA_SERVER_DISCOVERY_DELAY_MS);
}

static void euiLookupErrorOccurred(void)
{
  // The timer has expired and we don't know the server's EUI.
  // We treat the server discovery + EUI lookup as a single operation
  // and if either fails we delay a long time to allow any potential network
  // issues to be resolved.
  waitingForResponse = false;
  restartServerDiscoveryAfterDelay();
  return;
}

static void euiLookup(void)
{
  sl_802154_long_addr_t eui64;
  sl_status_t status;

  recordUpgradeStatus(BOOTLOAD_STATE_GET_SERVER_EUI);
  status = sl_zigbee_lookup_eui64_by_node_id(serverNodeId, eui64);

  if (status != SL_STATUS_OK) {
    // New discovery of the Server's EUI
    status = sl_zigbee_af_find_ieee_address(serverNodeId,
                                            sli_zigbee_af_ota_client_service_discovery_callback);
    if (status != SL_STATUS_OK) {
      // Discovery was never initiated.
      euiLookupErrorOccurred();
      return;
    }
    discoverBusy = true;
    otaPrintln("OTA Service Discovery in progress");
    recordUpgradeStatus(BOOTLOAD_STATE_GET_SERVER_EUI);
    waitingForResponse = true;
    return; // allow the EUI to resolve
  } // Else
    // We happen to know the server's EUI without discovery, keep going.

  recordServerEuiAndGoToNextState(eui64);
}

static void putImageInfoInMessage(void)
{
  (void) sl_zigbee_af_put_int16u_in_resp(currentDownloadFile.manufacturerId);
  (void) sl_zigbee_af_put_int16u_in_resp(currentDownloadFile.imageTypeId);
  (void) sl_zigbee_af_put_int32u_in_resp(currentDownloadFile.firmwareVersion);
}

#ifdef ADAPTIV_LIGHT
extern sl_zigbee_af_ota_image_id_t sli_zigbee_af_ota_find_image_id_by_index(uint8_t index);

#endif // ADAPTIV_LIGHT
static BootloadState determineDownloadFileStatus(void)
{
  uint32_t currentOffset;
  sl_zigbee_af_ota_storage_status_t
    status = sl_zigbee_af_ota_storage_check_temp_data_cb(&currentOffset,
                                                         &totalImageSize,
                                                         &currentDownloadFile);

  if (status == SL_ZIGBEE_AF_OTA_STORAGE_PARTIAL_FILE_FOUND) {
    otaPrintFlush();
    otaPrintln("Partial file download found, continuing from offset 0x%08X",
               currentOffset);
    otaPrintFlush();
    updateCurrentOffset(currentOffset);
    updateDownloadFileVersion(currentDownloadFile.firmwareVersion);
    sli_zigbee_af_print_percentage_set_start_and_end(0, totalImageSize);
    return BOOTLOAD_STATE_DOWNLOAD;
  } else if (status == SL_ZIGBEE_AF_OTA_STORAGE_SUCCESS) {
    sl_zigbee_af_ota_image_id_t currentVersionInfo;
    otaPrintln("Found fully downloaded file in storage (version 0x%08X).",
               currentDownloadFile.firmwareVersion);
    sl_zigbee_af_ota_client_version_info_cb(&currentVersionInfo, NULL);
    if (currentVersionInfo.firmwareVersion != currentDownloadFile.firmwareVersion) {
      otaPrintln("Found file in storage with different version (0x%08X) than current version (0x%08X)",
                 currentDownloadFile.firmwareVersion,
                 currentVersionInfo.firmwareVersion);
      return BOOTLOAD_STATE_VERIFY_IMAGE;
    } else {
       otaPrintln("File in storage is same as current running version (0x%08X)",
                 currentVersionInfo.firmwareVersion);
#ifdef ADAPTIV_LIGHT
       sl_zigbee_af_ota_image_id_t id = sli_zigbee_af_ota_find_image_id_by_index(0);
       sl_zigbee_af_ota_storage_status_t af_status = sl_zigbee_af_ota_storage_delete_image_cb(&id);

       if ((SL_ZIGBEE_AF_OTA_STORAGE_SUCCESS == af_status)
            || (SL_ZIGBEE_AF_OTA_STORAGE_OPERATION_IN_PROGRESS == af_status))
       {
          otaPrintln("Image delete%p.",
          (SL_ZIGBEE_AF_OTA_STORAGE_OPERATION_IN_PROGRESS == af_status
             ? " in progress"
             : "d"));
       }
       else
       {
         otaPrintln("Failed to delete image");
       }
#endif // ADAPTIV_LIGHT
    }
  } else {
    otaPrintln("No image found in storage.");
  }

  sl_zigbee_af_app_flush();

  return BOOTLOAD_STATE_QUERY_NEXT_IMAGE;
}

static void determineNextState(void)
{
  currentBootloadState = determineDownloadFileStatus();

  switch (currentBootloadState) {
    case BOOTLOAD_STATE_QUERY_NEXT_IMAGE:
      queryNextImage(SEND_QUERY_NOW,
                     false); // query error?
      break;
    case BOOTLOAD_STATE_DOWNLOAD:
    {
      sl_zigbee_af_ota_storage_status_t status = sl_zigbee_af_ota_storage_driver_prepare_to_resume_download_cb();
      errors = 0;
      recordUpgradeStatus(BOOTLOAD_STATE_DOWNLOAD);
      if (status == SL_ZIGBEE_AF_OTA_STORAGE_SUCCESS) {
        updateImageTypeIdAttribute(currentDownloadFile.imageTypeId);
        continueImageDownload();
      } else if (status != SL_ZIGBEE_AF_OTA_STORAGE_OPERATION_IN_PROGRESS) {
        downloadAndVerifyFinish(SL_ZIGBEE_AF_OTA_CLIENT_ABORTED);
      } // For operation-in-progress we fall-through and wait for the callback
        // later.
    }
    break;
    case BOOTLOAD_STATE_VERIFY_IMAGE:
      updateImageTypeIdAttribute(currentDownloadFile.imageTypeId);
      continueImageVerification(SL_ZIGBEE_AF_IMAGE_UNKNOWN);
      break;
    case BOOTLOAD_STATE_WAITING_FOR_UPGRADE_MESSAGE:
      askServerToRunUpgrade(START_NEW_TIMER);
      break;
    default:
      // Do nothing.  No other states should reach here.
      break;
  }
}

static void recordUpgradeStatus(BootloadState state)
{
  uint8_t upgradeStatus = bootloadStateToExternalState[state];
  if (currentBootloadState != state) {
    sl_zigbee_af_core_flush();
#ifdef ADAPTIV_LIGHT
    otaPrintln("Bootload state: %s  ep:%d",
               bootloadStateNames[state], myEndpoint);
#else  // ADAPTIV_LIGHT
    otaPrintln("Bootload state: %s",
               bootloadStateNames[state]);
#endif // ADAPTIV_LIGHT
    sl_zigbee_af_core_flush();
#ifdef OTA_DIAG
    if (state == BOOTLOAD_STATE_DOWNLOAD) {
      ota_diag_tx_download_start();
    }
    ota_diag_tx_set_bootload_state((uint8_t)state);
#endif
  }
  currentBootloadState = state;

  (void) sl_zigbee_af_write_attribute(myEndpoint,
                                      ZCL_OTA_BOOTLOAD_CLUSTER_ID,
                                      ZCL_IMAGE_UPGRADE_STATUS_ATTRIBUTE_ID,
                                      CLUSTER_MASK_CLIENT,
                                      (uint8_t*)&upgradeStatus,
                                      ZCL_ENUM8_ATTRIBUTE_TYPE);
}

static sl_zigbee_af_status_t commandParse(bool defaultResponse,
                                          sl_zigbee_af_cluster_command_t* message)
{
  uint8_t commandId = (message->buffer[(ZCL_COMMAND_ID_INDEX
                                        + (uint8_t)defaultResponse)]);
  uint8_t index = SL_ZIGBEE_AF_ZCL_OVERHEAD;
  sl_status_t sendStatus = SL_STATUS_FAIL;

  if (commandId > EM_AF_OTA_MAX_COMMAND_ID) {
    otaPrintln("Bad OTA command: 0x%02X", commandId);
    return SL_ZIGBEE_ZCL_STATUS_INVALID_FIELD;
  }

  if (!defaultResponse && message->bufLen < sli_zigbee_af_ota_min_message_lengths[commandId]) {
    otaPrintln("OTA command 0x%02X too short (len %d < min %d)",
               commandId,
               message->bufLen,
               sli_zigbee_af_ota_min_message_lengths[commandId]);
    return SL_ZIGBEE_ZCL_STATUS_MALFORMED_COMMAND;
  }

  if (message->source != serverNodeId
      && currentBootloadState >= BOOTLOAD_STATE_DISCOVER_SERVER
      && commandId != ZCL_IMAGE_NOTIFY_COMMAND_ID) {
    otaPrintln("OTA command from unrecognized server 0x%04X.  My OTA server: 0x%04X",
               message->source,
               serverNodeId);
    return SL_ZIGBEE_ZCL_STATUS_NOT_AUTHORIZED;
  }

  // While not all command validation has taken place at this point, we
  // flag that we are not waiting for a response anymore.  We want to make sure
  // that our sleepy can go to sleep if it wants.  The likelihood of an
  // invalid command followed by a properly formatted one is extremely low.
  // Either the server knows the correct format or it doesn't.
  waitingForResponse = false;

  // NOTE:  In order to support Default Response, we list the CLIENT commands here
  // as well in case the server used that to respond.
  switch (commandId) {
    case ZCL_IMAGE_NOTIFY_COMMAND_ID: {
      bool broadcast = (SL_ZIGBEE_INCOMING_UNICAST != message->type);
#ifdef ADAPTIV_LIGHT
      // Stock behavior: when no OTA server is known yet (NONE, DELAY or
      // DISCOVER_SERVER), any Image Notify immediately starts a broadcast
      // Match Descriptor discovery, without looking at the payload.  On a
      // large network every device does this at once and the network floods,
      // and devices of other image types end up querying the server too.
      // Instead: ignore broadcasts that aren't for our image (mfg ID / image
      // type / same version) or that lose the query jitter draw, and adopt
      // the sender of an accepted notify as our OTA server - it is one by
      // definition - so no discovery broadcast is needed at all.
      //
      // Switching servers while idle: in QUERY_NEXT_IMAGE (server known, no
      // download in progress) an accepted notify from a DIFFERENT server
      // proves that server has an image for us, so we adopt it in place of
      // the current one.  Otherwise, with two OTA servers on the network,
      // whichever notified first would keep every device and the second
      // could never update them.  To switch, a broadcast must name our
      // image type (payload type >= 2); a unicast is always honored.
      // A notify from our current server is handled by imageNotifyParse()
      // below, as before.
      //
      // From GET_SERVER_EUI through the download, verify and upgrade
      // states, notifies from other servers are ignored and commands from
      // them are rejected above, so a download never changes server partway.
      if (currentBootloadState != BOOTLOAD_STATE_QUERY_NEXT_IMAGE
          || message->source != serverNodeId) {
        bool switching = (currentBootloadState == BOOTLOAD_STATE_QUERY_NEXT_IMAGE);
        if (currentBootloadState > BOOTLOAD_STATE_DISCOVER_SERVER
            && !switching) {
          otaPrintln("Got unexpected %s.  Ignored.",
                     "Image notify");
          return SL_ZIGBEE_ZCL_STATUS_FAILURE;
        }
        if (switching && broadcast
            && sl_zigbee_af_get_int8u(message->buffer, index, message->bufLen)
               < IMAGE_NOTIFY_MFG_AND_IMAGE_TYPE) {
          otaPrintln("Image notify from 0x%04X doesn't name an image type; "
                     "staying with OTA server 0x%04X",
                     message->source,
                     serverNodeId);
          return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
        }
        #ifdef IGNORE_LOOPBACK_SERVER
        if (message->source == sl_zigbee_af_get_node_id()) {
          return SL_ZIGBEE_ZCL_STATUS_NOT_AUTHORIZED;
        }
        #endif // IGNORE_LOOPBACK_SERVER
        if (ignoreNonTrustCenter && message->source != 0x0000) {
          otaPrintln("Ignoring 0x%04X OTA server in search of TC",
                     message->source);
          return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
        }
        if (broadcast
            && !adaptivBroadcastImageNotifyAccepted(message->buffer,
                                                    index,
                                                    message->bufLen)) {
          return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
        }
        if (discoverBusy) {
          // A periodic/start-up Match Descriptor discovery is already in
          // flight; let it finish rather than racing it.
          otaPrintln("Image notify: server discovery already in progress");
          return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
        }
        if (!broadcast) {
          sendStatus = sl_zigbee_af_send_default_response(message, SL_ZIGBEE_ZCL_STATUS_SUCCESS);
          if (SL_STATUS_OK != sendStatus) {
            otaPrintln("OTA: failed to send %s response: 0x%02X",
                       "default",
                       sendStatus);
          }
        }
        // A unicast notify is addressed to this device only (no flood risk),
        // so proceed right away, as the spec asks.
        adaptivAdoptNotifyServer(message->source,
                                 message->apsFrame->sourceEndpoint,
                                 broadcast);
        return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
      }
#else  // ADAPTIV_LIGHT
      if (currentBootloadState != BOOTLOAD_STATE_QUERY_NEXT_IMAGE) {
        if (currentBootloadState < BOOTLOAD_STATE_DISCOVER_SERVER) {
          // If the server wants us to upgrade before we complete our discovery
          // backoff, we should start the discovery right now.
          sl_zigbee_af_ota_client_start_cb();
        } else if (currentBootloadState == BOOTLOAD_STATE_DISCOVER_SERVER) {
          // If we receive an image notfiy command while in the process of
          // discovering a server, we should immediately start discovery
          #ifdef IGNORE_LOOPBACK_SERVER
          if (message->source == sl_zigbee_af_get_node_id()) {
            return SL_ZIGBEE_ZCL_STATUS_NOT_AUTHORIZED;
          }
          #endif // IGNORE_LOOPBACK_SERVER
          otaPrintln("Got unexpected %s.  Start discovery.",
                     "Image Notify");
          startServerDiscovery();
          if (!broadcast) {
            sendStatus = sl_zigbee_af_send_default_response(message, SL_ZIGBEE_ZCL_STATUS_SUCCESS);
            if (SL_STATUS_OK != sendStatus) {
              otaPrintln("OTA: failed to send %s response: 0x%02X",
                         "default",
                         sendStatus);
            }
          }
          return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
        } else {
          otaPrintln("Got unexpected %s.  Ignored.",
                     "Image notify");
          return SL_ZIGBEE_ZCL_STATUS_FAILURE;
        }
      }
#endif // ADAPTIV_LIGHT
      if (!broadcast) {
        sendStatus = sl_zigbee_af_send_default_response(message, SL_ZIGBEE_ZCL_STATUS_SUCCESS);
        if (SL_STATUS_OK != sendStatus) {
          otaPrintln("OTA: failed to send %s response: 0x%02X",
                     "default",
                     sendStatus);
        } else if (!(message->buffer[0] & ZCL_DISABLE_DEFAULT_RESPONSE_MASK)) {
          otaPrintln("OTA: Default response for Image notify, status 0x%02X",
                     sendStatus);
        } else {
          // Do nothing
        }
      }
      return imageNotifyParse(broadcast, message->buffer, index, message->bufLen);
    }
    case ZCL_QUERY_NEXT_IMAGE_RESPONSE_COMMAND_ID:
    case ZCL_QUERY_NEXT_IMAGE_REQUEST_COMMAND_ID: {
      if (currentBootloadState != BOOTLOAD_STATE_QUERY_NEXT_IMAGE) {
        otaPrintln("Got unexpected %s.  Ignored.",
                   "Query next image response");
        return SL_ZIGBEE_ZCL_STATUS_FAILURE;
      }
      return queryNextImageResponseParse(message->buffer,
                                         index + defaultResponse,
                                         message->bufLen);
    }
    case ZCL_IMAGE_PAGE_REQUEST_COMMAND_ID:
    case ZCL_IMAGE_BLOCK_REQUEST_COMMAND_ID:
    case ZCL_IMAGE_BLOCK_RESPONSE_COMMAND_ID: {
      if (currentBootloadState != BOOTLOAD_STATE_DOWNLOAD) {
        otaPrintln("Got unexpected %s.  Ignored.",
                   "Image block response");
        return SL_ZIGBEE_ZCL_STATUS_FAILURE;
      }
      return imageBlockResponseParse(message->buffer,
                                     index + defaultResponse,
                                     message->bufLen);
    }
    case ZCL_UPGRADE_END_RESPONSE_COMMAND_ID:
    case ZCL_UPGRADE_END_REQUEST_COMMAND_ID: {
      if ((currentBootloadState != BOOTLOAD_STATE_WAITING_FOR_UPGRADE_MESSAGE)
          && (currentBootloadState != BOOTLOAD_STATE_UPGRADE_VIA_OUT_OF_BAND)) {
        otaPrintln("Got unexpected %s.  Ignored.",
                   "Upgrade end response");
        return SL_ZIGBEE_ZCL_STATUS_FAILURE;
      }
      return upgradeEndResponseParse((defaultResponse
                                      ? message->buffer[index]
                                      : SL_ZIGBEE_ZCL_STATUS_SUCCESS),
                                     message->buffer,
                                     message->bufLen);
    }
    default:
      // Fall through. Already printed info about the bad command ID.
      break;
  }
  return SL_ZIGBEE_ZCL_STATUS_UNSUP_COMMAND;
}

sl_zigbee_af_zcl_request_status_t sl_zigbee_af_ota_client_incoming_message_raw_cb(sl_zigbee_af_cluster_command_t* message)
{
  sl_status_t sendStatus;
  sl_zigbee_af_status_t zclStatus = commandParse(false,   // default response?
                                                 message);
  if (zclStatus) {
    sl_zigbee_af_ota_bootload_cluster_flush();
    sl_zigbee_af_ota_bootload_cluster_println("%s: failed parsing OTA cmd 0x%02X",
                                              "Error",
                                              message->commandId);
    if (message->type == SL_ZIGBEE_INCOMING_BROADCAST) {
      // We don't want to respond to invalid broadcast messages with
      // a default response.
      return SL_ZIGBEE_ZCL_STATUS_INTERNAL_COMMAND_HANDLED;
    }
    sendStatus = sl_zigbee_af_send_default_response(message, zclStatus);
    if (SL_STATUS_OK != sendStatus) {
      sl_zigbee_af_ota_bootload_cluster_println("OTA: failed to send %s response: 0x%02X",
                                                "default",
                                                sendStatus);
    }
  }

  return SL_ZIGBEE_ZCL_STATUS_INTERNAL_COMMAND_HANDLED;
}

void sl_zigbee_af_ota_bootload_cluster_client_default_response_cb(uint8_t endpoint,
                                                                  uint8_t commandId,
                                                                  sl_zigbee_af_status_t status)
{
  sl_zigbee_af_cluster_command_t* command = sl_zigbee_af_current_command();

  if (endpoint != myEndpoint) {
    return;
  }
  if (status == SL_ZIGBEE_ZCL_STATUS_SUCCESS) {
    // The only default response we care about is non-success values.
    // That will mean the server failed processing for some reason,
    // or wants to abort.  Successful responses will send a non-default
    // response message.
    return;
  }
  otaPrintln("OTA Default response to command ID 0x%02X, status 0x%02X",
             commandId,
             status);

  commandParse(true, // default response?
               command);
}

// The buffer must point to the start of the image notify command,
// not the start of the ZCL frame.  It is assumed that the length
// of the buffer is minimum for image notify command.
static sl_zigbee_af_status_t imageNotifyParse(bool broadcast,
                                              uint8_t* buffer,
                                              uint8_t index,
                                              uint8_t length)
{
  uint16_t manufacturerId;
  uint16_t imageTypeId;
  sl_zigbee_af_ota_image_id_t myId;
  uint8_t payloadType = sl_zigbee_af_get_int8u(buffer, index, length);
  uint8_t queryJitter = sl_zigbee_af_get_int8u(buffer, index + 1, length);
  index += 2;

  if (!broadcast) {
    // Spec says to always respond to unicasts regardless of the parameters.
    otaPrintln("%s unicast, querying",
               "Image notify command");
    goto sendQuery;
  }

  sl_zigbee_af_ota_client_version_info_cb(&myId, NULL);

  // We assume that if the message is broadcast then our ZCL
  // code will NOT send the default response.

  if (payloadType > IMAGE_NOTIFY_LAST_VALID_TYPE) {
    otaPrintln("%s %s payload type 0x%02X",
               "Invalid",
               "Image notify command",
               payloadType);
    return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
  }
  if (queryJitter < 1 || queryJitter > 100) {
    otaPrintln("%s %s: out of range jitter %d",
               "Invalid",
               "Image notify command",
               queryJitter);
    return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
  }
  if (length != imageNotifyPayloadLengths[payloadType]) {
    otaPrintln("%s %s: payload length doesn't match type 0x%02X (%d < %d)",
               "Invalid",
               "Image notify command",
               payloadType,
               length,
               imageNotifyPayloadLengths[payloadType]);
    // Although this truly is an error, we don't send a response because it could
    // be a broadcast.
    return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
  }

  if (payloadType >= IMAGE_NOTIFY_MANUFACTURER_ONLY_TYPE) {
    manufacturerId = sl_zigbee_af_get_int16u(buffer, index, length);
    index += 2;
    if (manufacturerId != myId.manufacturerId) {
      otaPrintln("%s %s due to non-matching manufacturer ID",
                 "Ignoring",
                 "Image notify command");
      return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
    }
  }

  if (payloadType >= IMAGE_NOTIFY_MFG_AND_IMAGE_TYPE) {
    imageTypeId = sl_zigbee_af_get_int16u(buffer, index, length);
    index += 2;
    if (imageTypeId != myId.imageTypeId) {
      otaPrintln("%s %s due to non-matching image type ID",
                 "Ignoring",
                 "Image notify command");
      return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
    }
  }

  if (payloadType >= IMAGE_NOTIFY_FULL_VERSION_TYPE) {
    // Could add some additional checking about the minimum allowed version
    // number, but it can still be caught after the download.
    uint32_t version = sl_zigbee_af_get_int32u(buffer, index, length);
    index += 4;
    if (version == myId.firmwareVersion) {
      // Spec. says that if the firmware version matches, we should ignore.
      // A matching version number would be a re-install, which can only
      // be done via image notify by a unicast.  The server can force
      // a mass upgrade or downgrade by sending out a different version
      // than what devices have.
      otaPrintln("%s %s due to matching firmware version",
                 "Ignoring",
                 "Image notify command");
      return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
    }
  }

  // Check QueryJitter value.  For QueryJitter value less than a 'must response'
  // value (value of 100), we need to introduce jitter in our reply by picking
  // a random number between 1 and 100.  We only send reply if the value picked
  // is less than or equal to the QueryJitter value.
  if (queryJitter < 100) {
    uint8_t random = (((uint8_t)sl_zigbee_get_pseudo_random_number()) % 100) + 1;
    if (random > queryJitter) {
      otaPrintln("%s %s, Rx'd Jitter (0x%02X), Picked Jitter (0x%02X)",
                 "Ignoring",
                 "Image notify command",
                 queryJitter,
                 random);
      return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
    }
  }

  sendQuery:
#ifdef ADAPTIV_LIGHT
  // A matching broadcast reaches every device of this type at once; spread
  // the Query Next Image requests out.  We are already in the
  // QUERY_NEXT_IMAGE state, so the tick handler sends the query when the
  // timer expires.  Unicast notifies still query immediately.
  // If a delayed query is already pending from an earlier notify, keep that
  // delay rather than rescheduling (a server repeating its notify would
  // otherwise keep pushing the query back).
  if (broadcast) {
    uint16_t delaySeconds;
    if (adaptivDelayedQueryPending) {
      otaPrintln("Image notify: query next image already scheduled");
      return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
    }
    delaySeconds = adaptivRandomDelaySeconds(ADAPTIV_NOTIFY_QUERY_DELAY_MAX_S);
    otaPrintln("Image notify: sending query next image in %d s",
               delaySeconds);
    adaptivDelayedQueryPending = true;
    setTimer((uint32_t)delaySeconds * MILLISECOND_TICKS_PER_SECOND);
    return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
  }
#endif // ADAPTIV_LIGHT
  // By saying "timeout reached" we want to indicate that a new query should kick off
  // immediately.
  queryNextImage(SEND_QUERY_NOW,
                 false);  // query error occurred?
  return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
}

#ifdef ADAPTIV_LIGHT
// Returns a random delay in the range 1..maxSeconds.
static uint16_t adaptivRandomDelaySeconds(uint16_t maxSeconds)
{
  return (uint16_t)get_random_number((uint32_t)maxSeconds + 1UL, 1UL);
}

// Use the sender of an Image Notify as our OTA server instead of discovering
// one with a broadcast Match Descriptor request.  Then look up the server's
// EUI64 (from local tables, or with a unicast IEEE address request) and
// continue as after a normal discovery: determineNextState() resumes a
// partial download or sends the Query Next Image request.
// If 'delay' is set, everything that transmits waits a random
// 1..ADAPTIV_NOTIFY_QUERY_DELAY_MAX_S seconds first, so that a broadcast
// notify doesn't make every device transmit at once.
static void adaptivAdoptNotifyServer(sl_802154_short_addr_t nodeId,
                                     uint8_t endpoint,
                                     bool delay)
{
  if (currentBootloadState == BOOTLOAD_STATE_QUERY_NEXT_IMAGE) {
    otaPrintln("Switching OTA Server from 0x%04X", serverNodeId);
  }
  serverNodeId = nodeId;
  serverEndpoint = endpoint;
  errors = 0;
  waitingForResponse = false;
  // A query to the previous server may have been scheduled; this replaces it.
  adaptivDelayedQueryPending = false;
  otaPrintln("Setting OTA Server to 0x%04X (from Image notify)", serverNodeId);

  if (!delay) {
    adaptivEuiLookupPending = false;
    euiLookup();
    return;
  }

  {
    uint16_t delaySeconds = adaptivRandomDelaySeconds(ADAPTIV_NOTIFY_QUERY_DELAY_MAX_S);
    otaPrintln("Image notify: contacting OTA server in %d s", delaySeconds);
    // The tick handler calls euiLookup() when this expires.
    recordUpgradeStatus(BOOTLOAD_STATE_GET_SERVER_EUI);
    adaptivEuiLookupPending = true;
    setTimer((uint32_t)delaySeconds * MILLISECOND_TICKS_PER_SECOND);
  }
}

// Applies the same payload checks as imageNotifyParse() to a broadcast Image
// Notify received while no OTA server is known: returns false if the payload
// is invalid, the manufacturer ID or image type (when present) don't match
// ours, the version (when present) equals the one we are already running, or
// we lose the query jitter draw (QueryJitter < 100 means only that percentage
// of matching devices should respond - lets the server throttle a rollout).
// 'buffer' / 'index' point to the start of the Image Notify payload, as for
// imageNotifyParse().
static bool adaptivBroadcastImageNotifyAccepted(uint8_t* buffer,
                                                uint8_t index,
                                                uint8_t length)
{
  sl_zigbee_af_ota_image_id_t myId;
  uint8_t payloadType = sl_zigbee_af_get_int8u(buffer, index, length);
  uint8_t queryJitter = sl_zigbee_af_get_int8u(buffer, index + 1, length);
  index += 2;

  sl_zigbee_af_ota_client_version_info_cb(&myId, NULL);

  if (payloadType > IMAGE_NOTIFY_LAST_VALID_TYPE
      || queryJitter < 1 || queryJitter > 100
      || length != imageNotifyPayloadLengths[payloadType]) {
    otaPrintln("%s %s: invalid payload", "Ignoring", "Image notify command");
    return false;
  }

  if (payloadType >= IMAGE_NOTIFY_MANUFACTURER_ONLY_TYPE) {
    uint16_t manufacturerId = sl_zigbee_af_get_int16u(buffer, index, length);
    index += 2;
    if (manufacturerId != myId.manufacturerId) {
      otaPrintln("%s %s due to non-matching manufacturer ID",
                 "Ignoring",
                 "Image notify command");
      return false;
    }
  }

  if (payloadType >= IMAGE_NOTIFY_MFG_AND_IMAGE_TYPE) {
    uint16_t imageTypeId = sl_zigbee_af_get_int16u(buffer, index, length);
    index += 2;
    if (imageTypeId != myId.imageTypeId) {
      otaPrintln("%s %s due to non-matching image type ID",
                 "Ignoring",
                 "Image notify command");
      return false;
    }
  }

  if (payloadType >= IMAGE_NOTIFY_FULL_VERSION_TYPE) {
    uint32_t version = sl_zigbee_af_get_int32u(buffer, index, length);
    if (version == myId.firmwareVersion) {
      otaPrintln("%s %s due to matching firmware version",
                 "Ignoring",
                 "Image notify command");
      return false;
    }
  }

  if (queryJitter < 100) {
    uint8_t random = (((uint8_t)sl_zigbee_get_pseudo_random_number()) % 100) + 1;
    if (random > queryJitter) {
      otaPrintln("%s %s, Rx'd Jitter (0x%02X), Picked Jitter (0x%02X)",
                 "Ignoring",
                 "Image notify command",
                 queryJitter,
                 random);
      return false;
    }
  }

  return true;
}
#endif // ADAPTIV_LIGHT

static void startDownload(uint32_t newVersion)
{
  sl_zigbee_af_ota_storage_status_t status;
  otaPrintln("Starting download, Version 0x%08X",
             newVersion);
  sli_zigbee_af_print_percentage_set_start_and_end(0, totalImageSize);
  updateDownloadFileVersion(newVersion);
  updateCurrentOffset(0);
  updateMinBlockRequestPeriodAttribute(0);

  recordUpgradeStatus(BOOTLOAD_STATE_DOWNLOAD);

  errors = 0;

  status = sl_zigbee_af_ota_storage_clear_temp_data_cb();

  if (status == SL_ZIGBEE_AF_OTA_STORAGE_SUCCESS) {
    // For the "OTA Storage Simple" plugin, there is only one image.
    // A call to clear the temp data (above) will also wipe out a fully
    // downloaded image.  So we don't actually have to call
    // sl_zigbee_af_ota_storage_delete_image_cb() as well.  We only worry
    // about a result of EMBER_AF_OPERATION_IN_PROGRESS returned from the first
    // delete.

    // For the "OTA POSIX Filesystem" plugin there may be multiple
    // images, so we may have to delete the temp data AND another image
    // on disk.  However we assume that delete operations are extremely
    // fast and thus won't return EMBER_AF_OPERATION_IN_PROGRESS.

    sl_zigbee_af_ota_image_id_t oldImageId = sl_zigbee_af_ota_storage_search_cb(currentDownloadFile.manufacturerId,
                                                                                currentDownloadFile.imageTypeId,
                                                                                (hardwareVersion == 0xFFFF
                                                                                 ? NULL
                                                                                 : &hardwareVersion));

    if (sl_zigbee_af_is_ota_image_id_valid(&oldImageId)) {
      // Wipe out any existing file matching the same values as the one we
      // are going to download.

      status = sl_zigbee_af_ota_storage_delete_image_cb(&oldImageId);
      if (status != SL_ZIGBEE_AF_OTA_STORAGE_SUCCESS) {
        otaPrintln("Error: Failed to delete image.");
        downloadAndVerifyFinish(SL_ZIGBEE_AF_OTA_CLIENT_ABORTED);
        return;
      }
    }
    continueImageDownload();
  } else if (status == SL_ZIGBEE_AF_OTA_STORAGE_OPERATION_IN_PROGRESS) {
    // Disable the timer since we are waiting for the erase event to complete
    // and execute our callback, not the timer to expire.
    sl_zigbee_zcl_deactivate_client_tick(myEndpoint, ZCL_OTA_BOOTLOAD_CLUSTER_ID);
  } else {
    otaPrintln("Error: Failed to erase old temp data.");
    downloadAndVerifyFinish(SL_ZIGBEE_AF_OTA_CLIENT_ABORTED);
  }
}

// We expect that the minimum length for this command has already been checked.
static sl_zigbee_af_status_t queryNextImageResponseParse(uint8_t* buffer,
                                                         uint8_t index,
                                                         uint8_t length)
{
  uint8_t status;
  sl_zigbee_af_status_t zclStatus;
  sl_zigbee_af_ota_image_id_t imageId;
  bool isError = false;

  status = sl_zigbee_af_get_int8u(buffer, index, length);
  index++;

  if (status != SL_ZIGBEE_ZCL_STATUS_SUCCESS) {
    otaPrintln("%s returned 0x%02X.  No new image to download.",
               "Query next image response",
               status);
    zclStatus = SL_ZIGBEE_ZCL_STATUS_SUCCESS;
    goto queryNextImageResponseDone;
  }
  if (length < QUERY_NEXT_IMAGE_SUCCESS_RESPONSE_MIN_LENGTH) {
    otaPrintln("%s too short (%d < %d)",
               "Query next image response",
               length,
               QUERY_NEXT_IMAGE_SUCCESS_RESPONSE_MIN_LENGTH);
    zclStatus = SL_ZIGBEE_ZCL_STATUS_MALFORMED_COMMAND;
    isError = true;
    goto queryNextImageResponseDone;
  }
  otaPrintln("%s: New image is available for download.",
             "Query next image response");

  index += sli_zigbee_af_ota_parse_image_id_from_message(&imageId,
                                                         &(buffer[index]),
                                                         length - index);
  totalImageSize = sl_zigbee_af_get_int32u(buffer, index, length);

  if (imageId.manufacturerId != currentDownloadFile.manufacturerId
      || imageId.imageTypeId != currentDownloadFile.imageTypeId
      || totalImageSize == 0) {
    otaPrintln("%s is not using my image info.",
               "Query next image response");
    isError = true;
    zclStatus = SL_ZIGBEE_ZCL_STATUS_INVALID_FIELD;
    goto queryNextImageResponseDone;
  } else if (totalImageSize > sl_zigbee_af_ota_storage_driver_max_download_size_cb()) {
    otaPrintln("ERROR: Next Image is too big to store (0x%08X > 0x%08X)",
               totalImageSize,
               sl_zigbee_af_ota_storage_driver_max_download_size_cb());
    isError = true;
    zclStatus = SL_ZIGBEE_ZCL_STATUS_INSUFFICIENT_SPACE;
    goto queryNextImageResponseDone;
  } else if (imageId.firmwareVersion == currentDownloadFile.firmwareVersion) {
    otaPrintln("%s returned same FileVersion as currently installed.",
               "Query next image response");
    zclStatus = SL_ZIGBEE_ZCL_STATUS_SUCCESS;
    goto queryNextImageResponseDone;
  } else if (disableOtaDowngrades
             && imageId.firmwareVersion < currentDownloadFile.firmwareVersion) {
    otaPrintln("OTA Downgrades Disabled: FileVersion behind current installation");
    sendMessage(ZCL_UPGRADE_END_REQUEST_COMMAND_ID,
                SL_ZIGBEE_ZCL_STATUS_INVALID_IMAGE,
                SL_ZIGBEE_AF_RUN_UPGRADE_REQUEST_DELAY_MS);
    zclStatus = SL_ZIGBEE_ZCL_STATUS_SUCCESS;
    goto queryNextImageResponseDone;
  } else {
    // If an image is already available in storage,
    // verify whether the image on the server is newer than the stored image.
    // If the server's image is not newer, the stored image will be verified
    // instead of downloading the server's image
    uint32_t currentOffset;
#ifdef ADAPTIV_LIGHT
    // currentDownloadFile still holds our running image info (set by
    // queryNextImage() from the version info callback), and totalImageSize
    // the size of the server's image.  The storage check below overwrites
    // both with the stored image's header, so keep them for startDownload().
    sl_zigbee_af_ota_image_id_t runningImage = currentDownloadFile;
    uint32_t serverImageSize = totalImageSize;
#endif // ADAPTIV_LIGHT
    sl_zigbee_af_ota_storage_status_t
      otaStatus = sl_zigbee_af_ota_storage_check_temp_data_cb(&currentOffset,
                                                              &totalImageSize,
                                                              &currentDownloadFile);
#ifdef ADAPTIV_LIGHT
    // A stored image with the version we are already running is the image
    // we were upgraded with.  Installing it would change nothing, so don't
    // verify it (if it fails, we'd send Upgrade End Request INVALID_IMAGE
    // and wait a full query period).  Download the server's image instead;
    // startDownload() erases storage first.
    if (otaStatus == SL_ZIGBEE_AF_OTA_STORAGE_SUCCESS
        && currentDownloadFile.firmwareVersion == runningImage.firmwareVersion) {
      otaPrintln("Stored image is the running version (0x%08X); downloading 0x%08X instead.",
                 currentDownloadFile.firmwareVersion,
                 imageId.firmwareVersion);
      otaStatus = SL_ZIGBEE_AF_OTA_STORAGE_ERROR;
    }
#endif // ADAPTIV_LIGHT
    if (otaStatus == SL_ZIGBEE_AF_OTA_STORAGE_SUCCESS
        && imageId.firmwareVersion <= currentDownloadFile.firmwareVersion) {
      otaPrintln("Found fully downloaded file in storage (version 0x%08X).",
                 currentDownloadFile.firmwareVersion);
      updateImageTypeIdAttribute(currentDownloadFile.imageTypeId);
      continueImageVerification(SL_ZIGBEE_AF_IMAGE_UNKNOWN);
    } else {
#ifdef ADAPTIV_LIGHT
      // Download the server's image with its own size, not the stored one's.
      currentDownloadFile = runningImage;
      totalImageSize = serverImageSize;
#endif // ADAPTIV_LIGHT
      startDownload(imageId.firmwareVersion);
    }
    return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
  }

  queryNextImageResponseDone:
  queryNextImage(DELAY_BEFORE_SEND_QUERY,
                 isError);
  return zclStatus;
}

static void sendMessage(uint8_t cmdId, uint8_t upgradeEndStatus, uint32_t timer)
{
  uint8_t fieldControl = 0;
  uint8_t index;

  // Figure out the right app profile ID based on the endpoint descriptor
  index = sl_zigbee_af_index_from_endpoint(myEndpoint);
  if (0xFF == index || (index >= MAX_ENDPOINT_COUNT)) {
    otaPrintln("Invalid EP %d when trying to send OTA message.", myEndpoint);
    return;
  }

  uint8_t disable_default_response_mask = 0;

  if ( ZCL_IMAGE_PAGE_REQUEST_COMMAND_ID == cmdId ) {
    //Optional "disable default response" - Image page request
    disable_default_response_mask = SL_ZIGBEE_AF_DEFAULT_RESPONSE_POLICY_REQUESTS;
  }

  // Basic ZCL header information
  appResponseLength = 0;
  sl_zigbee_af_response_aps_frame.profileId = sl_zigbee_af_profile_id_from_index(index);
  sl_zigbee_af_response_aps_frame.sourceEndpoint = myEndpoint;
  (void) sl_zigbee_af_put_int8u_in_resp(ZCL_CLUSTER_SPECIFIC_COMMAND
                                        | disable_default_response_mask
                                        | ZCL_FRAME_CONTROL_CLIENT_TO_SERVER);
  (void) sl_zigbee_af_put_int8u_in_resp(sl_zigbee_af_next_sequence());
  (void) sl_zigbee_af_put_int8u_in_resp(cmdId);
  waitingForResponse = true;
  switch (cmdId) {
    case ZCL_QUERY_NEXT_IMAGE_REQUEST_COMMAND_ID:
    {
      if (hardwareVersion != SL_ZIGBEE_AF_INVALID_HARDWARE_VERSION) {
        fieldControl |= OTA_FIELD_CONTROL_HW_VERSION_PRESENT_BIT;
      }
      (void) sl_zigbee_af_put_int8u_in_resp(fieldControl);
      putImageInfoInMessage();
      if (hardwareVersion != SL_ZIGBEE_AF_INVALID_HARDWARE_VERSION) {
        (void) sl_zigbee_af_put_int16u_in_resp(hardwareVersion);
      }
    }
    break;

    case ZCL_IMAGE_BLOCK_REQUEST_COMMAND_ID:
    case ZCL_IMAGE_PAGE_REQUEST_COMMAND_ID:
#if defined(ZCL_USING_OTA_BOOTLOAD_CLUSTER_MINIMUM_BLOCK_REQUEST_PERIOD_ATTRIBUTE)
      if ((cmdId == ZCL_IMAGE_BLOCK_REQUEST_COMMAND_ID)
          && (DISABLE_FEATURE != MIN_BLOCK_PERIOD_UNITS)) {
        fieldControl |= OTA_FIELD_CONTROL_MIN_BLOCK_REQUEST_PRESENT_BIT;
      }
#endif
      (void) sl_zigbee_af_put_int8u_in_resp(fieldControl);
      putImageInfoInMessage();
      (void) sl_zigbee_af_put_int32u_in_resp(getCurrentOffset());
      (void) sl_zigbee_af_put_int8u_in_resp(usePageRequest
                                            ? EM_AF_PAGE_REQUEST_BLOCK_SIZE
                                            : MAX_CLIENT_DATA_SIZE);

      if (cmdId == ZCL_IMAGE_PAGE_REQUEST_COMMAND_ID) {
        (void) sl_zigbee_af_put_int16u_in_resp(SL_ZIGBEE_AF_PLUGIN_OTA_CLIENT_PAGE_REQUEST_SIZE);
        (void) sl_zigbee_af_put_int16u_in_resp(SL_ZIGBEE_AF_OTA_CLIENT_PAGE_REQUEST_SPACING_MS);
      } else {
#if defined(ZCL_USING_OTA_BOOTLOAD_CLUSTER_MINIMUM_BLOCK_REQUEST_PERIOD_ATTRIBUTE)
        if ((cmdId != ZCL_IMAGE_BLOCK_REQUEST_COMMAND_ID)
            || (DISABLE_FEATURE != MIN_BLOCK_PERIOD_UNITS)) {
          (void) sl_zigbee_af_put_int16u_in_resp(minBlockRequestPeriod);
        }
#endif
      }
      break;

    case ZCL_UPGRADE_END_REQUEST_COMMAND_ID:
      otaPrintln("Sending Upgrade End request.");
      sl_zigbee_af_core_flush();
      (void) sl_zigbee_af_put_int8u_in_resp(upgradeEndStatus);
      putImageInfoInMessage();
      if (upgradeEndStatus != 0) {
        waitingForResponse = false;
      }
      break;

    case ZCL_QUERY_SPECIFIC_FILE_REQUEST_COMMAND_ID:
    {
      sl_802154_long_addr_t myEui64;
      sl_zigbee_af_get_eui64(myEui64);
      sl_zigbee_af_put_block_in_resp(myEui64, EUI64_SIZE);
      putImageInfoInMessage();
      (void) sl_zigbee_af_put_int16u_in_resp(ZIGBEE_PRO_STACK_VERSION);
    }
    break;

    default:
      otaPrintln("%s: invalid cmdId 0x%02X", "Error", cmdId);
      return;
  } //end switch statement

  sl_zigbee_af_response_aps_frame.clusterId = ZCL_OTA_BOOTLOAD_CLUSTER_ID;
  sl_zigbee_af_response_aps_frame.sourceEndpoint = myEndpoint;
  sl_zigbee_af_response_aps_frame.destinationEndpoint = serverEndpoint;
  sl_zigbee_af_response_aps_frame.options |= SL_ZIGBEE_APS_OPTION_RETRY;
  {
    sl_status_t status = sl_zigbee_af_send_command_unicast(SL_ZIGBEE_OUTGOING_DIRECT, serverNodeId);
#ifdef OTA_DIAG
    if (cmdId == ZCL_IMAGE_BLOCK_REQUEST_COMMAND_ID) {
      ota_diag_request_sent(otaDiagNow(), (status == SL_STATUS_OK));
    }
#endif
    if (status != SL_STATUS_OK) {
      otaPrintln("Error:  Failed to send OTA command 0x%02X, status: 0x%02X",
                 cmdId, status);
    }
  }
  setTimer(timer);
}

static void queryNextImage(sli_zigbee_send_next_query_state_t sendQuery,
                           bool queryErrorOccurred)
{
#ifdef ADAPTIV_LIGHT
  // Every path that sends the query, or replaces the pending timer
  // (e.g. a query response arriving), comes through here.
  adaptivDelayedQueryPending = false;
#endif // ADAPTIV_LIGHT
  recordUpgradeStatus(BOOTLOAD_STATE_QUERY_NEXT_IMAGE);

  if (serverNodeId == SL_ZIGBEE_UNKNOWN_NODE_ID) {
    otaPrintln("Server unknown, falling back to discovery.");
    restartServerDiscoveryAfterDelay();
    return;
  }

  if (queryErrorOccurred) {
    errors++;
    if (errors >= SL_ZIGBEE_AF_PLUGIN_OTA_CLIENT_QUERY_ERROR_THRESHOLD) {
      otaPrintln("Maximum query errors hit (%d), starting search for new OTA server.\n",
                 SL_ZIGBEE_AF_PLUGIN_OTA_CLIENT_QUERY_ERROR_THRESHOLD);
      restartServerDiscoveryAfterDelay();
      return;
    }
  }

#ifdef ADAPTIV_LIGHT
  uint32_t next_random_time = get_random_number(
                       (SL_ZIGBEE_AF_OTA_QUERY_DELAY_MS + (1UL*60UL*1000UL)),
                       (SL_ZIGBEE_AF_OTA_QUERY_DELAY_MS - (1UL*60UL*1000UL)));

#endif // ADAPTIV_LIGHT
  if (sendQuery == SEND_QUERY_NOW) {
    if (!queryErrorOccurred) {
      errors = 0;
    }

    // Ask the client what image info to use in the query and
    // subsequent download.
    sl_zigbee_af_ota_client_version_info_cb(&currentDownloadFile,
                                            &hardwareVersion);

    sendMessage(ZCL_QUERY_NEXT_IMAGE_REQUEST_COMMAND_ID,
                0,                            // upgrade end status (ignored)
#ifdef ADAPTIV_LIGHT
                next_random_time);
                //JGRSL_ZIGBEE_AF_OTA_QUERY_DELAY_MS);
#else  // ADAPTIV_LIGHT
                SL_ZIGBEE_AF_OTA_QUERY_DELAY_MS);
#endif // ADAPTIV_LIGHT
  } else {
#ifdef ADAPTIV_LIGHT
    setTimer(next_random_time); // JGR
    //JGRsetTimer(SL_ZIGBEE_AF_OTA_QUERY_DELAY_MS);
#else  // ADAPTIV_LIGHT
    setTimer(SL_ZIGBEE_AF_OTA_QUERY_DELAY_MS);
#endif // ADAPTIV_LIGHT
  }
}

static void continueImageDownload(void)
{
  uint8_t commandId = ZCL_IMAGE_BLOCK_REQUEST_COMMAND_ID;
  uint32_t timer = SL_ZIGBEE_AF_PLUGIN_OTA_CLIENT_DOWNLOAD_DELAY_MS
                   ? SL_ZIGBEE_AF_PLUGIN_OTA_CLIENT_DOWNLOAD_DELAY_MS
                   : MESSAGE_TIMEOUT_BACKOFF_MS;
  bool send = true;

  recordUpgradeStatus(BOOTLOAD_STATE_DOWNLOAD);

  if (errors >= SL_ZIGBEE_AF_PLUGIN_OTA_CLIENT_DOWNLOAD_ERROR_THRESHOLD) {
    otaPrintln("Maximum number of download errors reach (%d), aborting.",
               errors);
    downloadAndVerifyFinish(SL_ZIGBEE_AF_OTA_CLIENT_ABORTED);
    return;
  }

  if (usePageRequest) {
    #if !defined(EZSP_HOST) && !defined(SL_ZIGBEE_TEST)
    //this will be enabled after successful ota download and reboot
    halInternalDisableWatchDog(0);
    #endif
    // Set the current offset for page request
    // or, Get the current offset if retrying image blocks
    sli_zigbee_af_page_request_client_status status = sli_zigbee_af_get_current_page_request_status();
    if (status == EM_AF_NO_PAGE_REQUEST) {
      timer = sli_zigbee_af_init_page_request_client(getCurrentOffset(),
                                                     totalImageSize);
      commandId = ZCL_IMAGE_PAGE_REQUEST_COMMAND_ID;
    } else {
      uint32_t offset;
      if (EM_AF_PAGE_REQUEST_ERROR
          == sli_zigbee_af_next_missed_block_request_offset(&offset)) {
        // Server is unreachable because page request caused us to get 0
        // response packets from the server when we should have received
        // a lot.
        errors++;
        send = false;
      } else {
        updateCurrentOffset(offset);
      }
    }
  }

  if (send) {
    sendMessage(commandId,
                0,         // upgrade end status (ignored)
                timer);
  } else {
    setTimer(timer);
  }
}

// A callback fired by the verification code.
void sli_zigbee_af_ota_verify_stored_data_finish(sl_zigbee_af_image_verify_status_t status)
{
  if (currentBootloadState == BOOTLOAD_STATE_VERIFY_IMAGE) {
    continueImageVerification(status);
  }
}

static bool downloadAndVerifyFinish(sl_zigbee_af_ota_download_result_t result)
{
  static const uint8_t zclStatusFromResult[] = {
    SL_ZIGBEE_ZCL_STATUS_SUCCESS,
    SL_ZIGBEE_ZCL_STATUS_ABORT,
    SL_ZIGBEE_ZCL_STATUS_INVALID_IMAGE,
    SL_ZIGBEE_ZCL_STATUS_ABORT,
    SL_ZIGBEE_ZCL_STATUS_ABORT,
    SL_ZIGBEE_ZCL_STATUS_ABORT,
  };
  uint8_t zclStatus;
  bool goAhead;

  if (currentBootloadState <= BOOTLOAD_STATE_QUERY_NEXT_IMAGE) {
    // We don't really care about the return code here.
    // The important thing is that we don't call the client's download
    // complete handler.
    return true;
  }

  goAhead = sl_zigbee_af_ota_client_download_complete_cb(result,
                                                         &currentDownloadFile);

  if (result == SL_ZIGBEE_AF_OTA_DOWNLOAD_AND_VERIFY_SUCCESS
      && !goAhead) {
    otaPrintln("Client verification failed.");
    result = SL_ZIGBEE_AF_OTA_CLIENT_ABORTED;
  }
  zclStatus = zclStatusFromResult[result];

  // We could automatically invalidate the image in temporary storage
  // when it is declared a bad image.
  // This can be done by the download complete callback instead.

  if (zclStatus == SL_ZIGBEE_ZCL_STATUS_SUCCESS) {
    askServerToRunUpgrade(START_NEW_TIMER);
  } else if (result != SL_ZIGBEE_AF_OTA_SERVER_ABORTED
             && currentBootloadState != BOOTLOAD_STATE_QUERY_NEXT_IMAGE) {
    // Report to the server that the download has failed.
    sendMessage(ZCL_UPGRADE_END_REQUEST_COMMAND_ID,
                zclStatus,
                SL_ZIGBEE_AF_RUN_UPGRADE_REQUEST_DELAY_MS);
  }
  updateDownloadedZigbeeStackVersionAttribute();

  if (zclStatus != SL_ZIGBEE_ZCL_STATUS_SUCCESS) {
    waitingForResponse = false;
    queryNextImage(DELAY_BEFORE_SEND_QUERY,
                   false);  // query error?
    // We've aborted! Update image type id attribute to indicate that we are not in an OTA process
    updateImageTypeIdAttribute(0xFFFF);
  }
  return (result == SL_ZIGBEE_ZCL_STATUS_SUCCESS);
}

static void continueImageVerification(sl_zigbee_af_image_verify_status_t status)
{
  recordUpgradeStatus(BOOTLOAD_STATE_VERIFY_IMAGE);

  if (status == SL_ZIGBEE_AF_IMAGE_UNKNOWN) {
    customVerifyStatus = NO_CUSTOM_VERIFY;
  } else if (status == SL_ZIGBEE_AF_IMAGE_GOOD) {
    // This is only called with status == GOOD when signature
    // verification has completed.  It is not called when
    // custom verification is done.
    customVerifyStatus = NEW_CUSTOM_VERIFY;
    status = SL_ZIGBEE_AF_IMAGE_VERIFY_IN_PROGRESS;
  }

  if (status == SL_ZIGBEE_AF_IMAGE_UNKNOWN
      || status == SL_ZIGBEE_AF_IMAGE_VERIFY_IN_PROGRESS) {
    uint32_t offset;
    uint32_t totalSize;
    sl_zigbee_af_ota_image_id_t id;

    // First a basic sanity check of the image to insure
    // the file has completely downloaded and the file format
    // is correct.
    if (status == SL_ZIGBEE_AF_IMAGE_UNKNOWN
        && (SL_ZIGBEE_AF_OTA_STORAGE_SUCCESS
            != sl_zigbee_af_ota_storage_check_temp_data_cb(&offset,
                                                           &totalSize,
                                                           &id))) {
      status = SL_ZIGBEE_AF_IMAGE_VERIFY_ERROR;
//      otaPrintln("sl_zigbee_af_ota_storage_check_temp_data_cb() failed.");
      goto imageVerifyDone;
    }

    if (customVerifyStatus != NO_CUSTOM_VERIFY) {
      status = sl_zigbee_af_ota_client_custom_verify_cb((customVerifyStatus
                                                         == NEW_CUSTOM_VERIFY),
                                                        &currentDownloadFile);
      customVerifyStatus = CUSTOM_VERIFY_IN_PROGRESS;
    } else {
      status = sli_zigbee_af_ota_image_signature_verify(MAX_DIGEST_CALCULATIONS_PER_CALL,
                                                        &currentDownloadFile,
                                                        (status == SL_ZIGBEE_AF_IMAGE_UNKNOWN
                                                         ? SL_ZIGBEE_AF_NEW_IMAGE_VERIFICATION
                                                         : SL_ZIGBEE_AF_CONTINUE_IMAGE_VERIFY));
    }

    if (status == SL_ZIGBEE_AF_IMAGE_VERIFY_IN_PROGRESS) {
      setTimer(SL_ZIGBEE_AF_PLUGIN_OTA_CLIENT_VERIFY_DELAY_MS);
      return;
    } else if (status == SL_ZIGBEE_AF_IMAGE_VERIFY_WAIT) {
      setTimer(0);
      return;
    } else if (status == SL_ZIGBEE_AF_NO_IMAGE_VERIFY_SUPPORT) {
      otaPrintln("No signature verification support, assuming image is okay.");
      customVerifyStatus = NEW_CUSTOM_VERIFY;
      setTimer(SL_ZIGBEE_AF_PLUGIN_OTA_CLIENT_VERIFY_DELAY_MS);
      return;
    } else {
      otaPrintln("%s verification %s: 0x%02X",
                 (customVerifyStatus == NO_CUSTOM_VERIFY
                  ? "Signature"
                  : "Custom"),
                 (status == SL_ZIGBEE_AF_IMAGE_GOOD
                  ? "passed"
                  : "FAILED"),
                 status);
    }
  }

  imageVerifyDone:
  downloadAndVerifyFinish((status == SL_ZIGBEE_AF_IMAGE_GOOD
                           ? SL_ZIGBEE_AF_OTA_DOWNLOAD_AND_VERIFY_SUCCESS
                           : SL_ZIGBEE_AF_OTA_VERIFY_FAILED));
}

static void askServerToRunUpgrade(bool timeout)
{
  recordUpgradeStatus(BOOTLOAD_STATE_WAITING_FOR_UPGRADE_MESSAGE);

  if (!timeout) {
    errors = 0;
  }

  if (errors >= SL_ZIGBEE_AF_PLUGIN_OTA_CLIENT_UPGRADE_WAIT_THRESHOLD) {
    otaPrintln("Maximum upgrade requests made (%d) without response from "
               "server.", SL_ZIGBEE_AF_PLUGIN_OTA_CLIENT_UPGRADE_WAIT_THRESHOLD);
    sli_zigbee_upgrade_timeout_policy_t upgradeTimeoutPolicy = getUpgradeTimeoutPolicy();
    if (UPGRADE_AFTER_TIMEOUT == upgradeTimeoutPolicy) {
      otaPrintln("Upgrading anyway");
      runUpgrade();
    } else {
      otaPrintln("Not applying upgrade due to sli_zigbee_upgrade_timeout_policy_t of 0x%02X",
                 upgradeTimeoutPolicy);
    }
    return;
  }
  sendMessage(ZCL_UPGRADE_END_REQUEST_COMMAND_ID,
              SL_ZIGBEE_ZCL_STATUS_SUCCESS,
              SL_ZIGBEE_AF_RUN_UPGRADE_REQUEST_DELAY_MS);
}

static bool storeData(uint32_t offset, uint32_t length, const uint8_t* data)
{
  return (SL_ZIGBEE_AF_OTA_STORAGE_SUCCESS
          == sl_zigbee_af_ota_storage_write_temp_data_cb(offset, length, data));
}

static sl_zigbee_af_status_t imageBlockResponseParse(uint8_t* buffer, uint8_t index, uint8_t length)
{
  sl_zigbee_af_ota_image_id_t imageId;
  uint32_t offset;
  uint32_t currentOffset;
  uint8_t dataSize;
  uint32_t minBlockRequestPeriodMs = minBlockRequestPeriod * MIN_BLOCK_PERIOD_UNITS;
  uint32_t timerMs = (SL_ZIGBEE_AF_PLUGIN_OTA_CLIENT_DOWNLOAD_DELAY_MS >= minBlockRequestPeriodMs
                      ? SL_ZIGBEE_AF_PLUGIN_OTA_CLIENT_DOWNLOAD_DELAY_MS
                      : (minBlockRequestPeriodMs));
  uint8_t status;
  uint32_t nextOffset;
  const uint8_t* imageData;
  sli_zigbee_af_page_request_client_status pageRequestStatus = EM_AF_NO_PAGE_REQUEST;

  if (NULL == buffer) {
    otaPrintln("OTA: ImageBlockReponse contains invalid or incomplete data");
    return SL_ZIGBEE_ZCL_STATUS_INVALID_VALUE;
  }

  status = sl_zigbee_af_get_int8u(buffer, index, length);

  index++;

  if (status == SL_ZIGBEE_ZCL_STATUS_WAIT_FOR_DATA) {
    uint32_t currentTime;
    uint32_t requestTime;
    uint32_t calculatedTimerMs;

    if (length < IMAGE_BLOCK_RESPONSE_WAIT_FOR_DATA_LENGTH_MIN) {
      return SL_ZIGBEE_ZCL_STATUS_MALFORMED_COMMAND;
    }
    currentTime = sl_zigbee_af_get_int32u(buffer, index, length);
    index += 4;
    requestTime = sl_zigbee_af_get_int32u(buffer, index, length);
    index += 4;

    if (!calculateTimer(currentTime, requestTime, &calculatedTimerMs)) {
      // Error printed by above function.
      calculatedTimerMs = CALCULATE_TIME_ERROR_IMAGE_BLOCK_DELAY_MS;
    }

    if ((DISABLE_FEATURE != MIN_BLOCK_PERIOD_UNITS)
        && (length >= IMAGE_BLOCK_RESPONSE_WAIT_FOR_DATA_MIN_BLOCK_RESPONSE_LENGTH)) {
      uint16_t temp = sl_zigbee_af_get_int16u(buffer,
                                              index,
                                              length);
      sl_zigbee_af_core_flush();
      otaPrintln("Updating Min Block Request Period to %d ms",
                 temp * MIN_BLOCK_PERIOD_UNITS);
      updateMinBlockRequestPeriodAttribute(temp);
      calculatedTimerMs += temp * MIN_BLOCK_PERIOD_UNITS;
    }

    sl_zigbee_af_core_flush();
    otaPrintln("Download delay by server %d ms", calculatedTimerMs);
    sl_zigbee_af_core_flush();
#ifdef OTA_DIAG
    ota_diag_wait_for_data();
#endif
    setTimer(calculatedTimerMs);
    // Abort the page request, else when the timer fires, it will be
    // misinterpreted as a page response timeout
    sli_zigbee_af_abort_page_request();
    return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
  } else if (status == SL_ZIGBEE_ZCL_STATUS_ABORT
             || status == SL_ZIGBEE_ZCL_STATUS_NO_IMAGE_AVAILABLE) {
    otaPrintln("Download aborted by server.");
    downloadAndVerifyFinish(SL_ZIGBEE_AF_OTA_SERVER_ABORTED);
    return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
  } else if (status == SL_ZIGBEE_ZCL_STATUS_UNSUP_COMMAND) {
    if (usePageRequest && sli_zigbee_af_handling_page_request_client()) {
      otaPrintln("Server doesn't support page request, only using block request.");
      usePageRequest = false;
      sli_zigbee_af_abort_page_request();
      continueImageDownload();
      return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
    } else {
      otaPrintln("Server returned 'unsupported cluster command'.");
      downloadAndVerifyFinish(SL_ZIGBEE_AF_OTA_SERVER_ABORTED);
      return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
    }
  } else if (status != SL_ZIGBEE_ZCL_STATUS_SUCCESS) {
    otaPrintln("Unknown %s status code 0x%02X",
               "Image block response",
               status);
    return SL_ZIGBEE_ZCL_STATUS_INVALID_VALUE;
  } // Else status == success.  Keep going

  if (length < IMAGE_BLOCK_RESPONSE_SUCCESS_MIN_LENGTH) {
    return SL_ZIGBEE_ZCL_STATUS_MALFORMED_COMMAND;
  }

  index += sli_zigbee_af_ota_parse_image_id_from_message(&imageId,
                                                         &(buffer[index]),
                                                         length);
  offset = sl_zigbee_af_get_int32u(buffer, index, length);
  index += 4;
  dataSize = sl_zigbee_af_get_int8u(buffer, index, length);
  index += 1;
  imageData = buffer + index;

  if ((length - index) < dataSize) {
    otaPrintln("%s has data size (%d) smaller than actual packet size (%d).",
               "Image block response",
               dataSize,
               length - index);
    return SL_ZIGBEE_ZCL_STATUS_MALFORMED_COMMAND;
  }

  if (!usePageRequest
      || sli_zigbee_af_get_current_page_request_status() != EM_AF_WAITING_PAGE_REQUEST_REPLIES) {
    // For normal image block request transactions, all blocks should be in order.
    // For page request, we may receive them out of order, or just miss packets.
    currentOffset = getCurrentOffset();
    if (offset != currentOffset) {
      otaPrintln("%s error: Expected offset 0x%08X, but got 0x%08X.  Ignoring",
                 "Image block response",
                 currentOffset,
                 offset);
#ifdef OTA_DIAG
      ota_diag_response_dropped();
#endif
      return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
    }
  }

  if (0 != memcmp(&currentDownloadFile,
                  &imageId,
                  sizeof(sl_zigbee_af_ota_image_id_t))
      || dataSize > MAX_CLIENT_DATA_SIZE) {
    otaPrintln("%s info did not match my expected info.  Dropping.",
               "Image block response");
#ifdef OTA_DIAG
    ota_diag_response_dropped();
#endif
    return SL_ZIGBEE_ZCL_STATUS_INVALID_VALUE;
  }

  // Configure image type id attribute if this is the first block we are reading
  if (currentOffset == 0x0000) {
    updateImageTypeIdAttribute(imageId.imageTypeId);
  }

  errors = 0;

  // We want to make sure we don't write the same block twice.  For
  // page-erase-required EEPROM parts this won't work.
  if (usePageRequest && sli_zigbee_af_handling_page_request_client()) {
    pageRequestStatus = sli_zigbee_af_note_received_block_for_page_request_client(offset);
    if (pageRequestStatus == EM_AF_BLOCK_ALREADY_RECEIVED) {
      return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
    }
  }

#ifdef OTA_DIAG
  ota_diag_block_rx(otaDiagNow(), offset, dataSize, minBlockRequestPeriod);
  bool stored = storeData(offset, dataSize, imageData);
  ota_diag_block_written(otaDiagNow());
  if (!stored) {
#else
  if (!storeData(offset, dataSize, imageData)) {
#endif
    otaPrintln("Failed to write to storage device!");
    downloadAndVerifyFinish(SL_ZIGBEE_AF_OTA_CLIENT_ABORTED);
    // The downloadAndVerifyFinish() function will return it's only status
    // to the message.  No need to send ours.
    return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
  }

  nextOffset = offset + dataSize;

  if (usePageRequest && sli_zigbee_af_handling_page_request_client()) {
    if (pageRequestStatus == EM_AF_PAGE_REQUEST_ERROR) {
      downloadAndVerifyFinish(SL_ZIGBEE_AF_OTA_CLIENT_ABORTED);
      // We still return success to indicate we processed the message correctly.
      return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
    } else if (pageRequestStatus == EM_AF_WAITING_PAGE_REQUEST_REPLIES) {
      return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
    } else if (pageRequestStatus == EM_AF_PAGE_REQUEST_COMPLETE) {
      nextOffset = sli_zigbee_af_get_finished_page_request_offset();
    } else { // EM_AF_RETRY_MISSED_PACKETS
      timerMs = sli_zigbee_af_get_page_request_missed_packet_delay_ms();
    }
  }

  offset = updateCurrentOffset(nextOffset);

#if defined(SL_ZIGBEE_TEST)
  {
    uint8_t percentageComplete =
      sli_zigbee_af_print_percentage_update("Download",
                                            DOWNLOAD_PERCENTAGE_UPDATE_RATE,
                                            offset);
    if (percentageComplete != 100 && percentageComplete >= sli_zigbee_af_ota_client_stop_download_percentage) {
      otaPrintln("Artificially stopping download at %d%%", sli_zigbee_af_ota_client_stop_download_percentage);
      return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
    }
  }
#else
  sli_zigbee_af_print_percentage_update("Download",
                                        DOWNLOAD_PERCENTAGE_UPDATE_RATE,
                                        offset);
#endif

  if (offset >= totalImageSize) {
    sl_zigbee_af_ota_storage_finish_download_cb(offset);
    continueImageVerification(SL_ZIGBEE_AF_IMAGE_UNKNOWN);
    return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
  } else {
    if (!setTimer(timerMs)) {
      // Continue download right now
      continueImageDownload();
    } // else (fall through)
      // timer set, wait for next event to fire
  }
  return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
}

static sl_zigbee_af_status_t upgradeEndResponseParse(uint8_t status,
                                                     uint8_t* buffer,
                                                     uint8_t length)
{
  sl_zigbee_af_ota_image_id_t serverSentId;
  uint32_t waitTime;
  uint32_t currentTime, upgradeTime;
  uint8_t index = SL_ZIGBEE_AF_ZCL_OVERHEAD;

  if (status) {
    otaPrintln("Server aborted upgrade, status: 0x%02X",
               status);
    downloadAndVerifyFinish(SL_ZIGBEE_AF_OTA_SERVER_ABORTED);
    return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
  }

  index += sli_zigbee_af_ota_parse_image_id_from_message(&serverSentId,
                                                         &(buffer[index]),
                                                         length);

  if ((serverSentId.manufacturerId != currentDownloadFile.manufacturerId)
      && (serverSentId.manufacturerId != MFG_ID_WILD_CARD)) {
    sl_zigbee_af_ota_bootload_cluster_print("Error: %s had invalid %s: ",
                                            "Upgrade end response",
                                            "manufacturer ID");
    otaPrintln("0x%04X", serverSentId.manufacturerId);
    return SL_ZIGBEE_ZCL_STATUS_INVALID_VALUE;
  }
  if ((serverSentId.imageTypeId != currentDownloadFile.imageTypeId)
      && (serverSentId.imageTypeId != IMAGE_TYPE_WILD_CARD)) {
    sl_zigbee_af_ota_bootload_cluster_print("Error: %s had invalid %s: ",
                                            "Upgrade end response",
                                            "image type ID");
    otaPrintln("0x%04X", serverSentId.imageTypeId);
    return SL_ZIGBEE_ZCL_STATUS_INVALID_VALUE;
  }
  if ((serverSentId.firmwareVersion != currentDownloadFile.firmwareVersion
       && serverSentId.firmwareVersion != FILE_VERSION_WILD_CARD)) {
    sl_zigbee_af_ota_bootload_cluster_print("Error: %s had invalid %s: ",
                                            "Upgrade end response",
                                            "file version");
    otaPrintln("0x%08X", serverSentId.firmwareVersion);
    return SL_ZIGBEE_ZCL_STATUS_INVALID_VALUE;
  }
  currentTime = sl_zigbee_af_get_int32u(buffer, index, length);
  index += 4;
  upgradeTime = sl_zigbee_af_get_int32u(buffer, index, length);

  sli_zigbee_upgrade_activation_policy_t upgradeActivationPolicy = getUpgradeActivationPolicy();

  if (WAIT_FOR_UPGRADE_MESSAGE == upgradeTime) {
    switch (upgradeActivationPolicy) {
      case SERVER_ACTIVATION:
        recordUpgradeStatus(BOOTLOAD_STATE_WAITING_FOR_UPGRADE_MESSAGE);
        setTimer(WAIT_FOR_UPGRADE_DELAY_MS);
        break;
      case OUT_OF_BAND_ACTIVATION:
        recordUpgradeStatus(BOOTLOAD_STATE_UPGRADE_VIA_OUT_OF_BAND);
        setTimer(WAIT_FOR_OUT_OF_BAND_ACTIVATION_MS);
        break;
      default:
        break;
    }
    return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
  } else {
    if (OUT_OF_BAND_ACTIVATION == upgradeActivationPolicy) {
      recordUpgradeStatus(BOOTLOAD_STATE_UPGRADE_VIA_OUT_OF_BAND);
      setTimer(WAIT_FOR_OUT_OF_BAND_ACTIVATION_MS);
      return SL_ZIGBEE_ZCL_STATUS_NOT_AUTHORIZED;
    }
  }

  // NOTE:  Current Time and Upgrade Time are in SECONDS since epoch.
  // Our timer uses MILISECONDS.  calculateTimer() will give us the MS delay.

  if (!calculateTimer(currentTime, upgradeTime, &waitTime)) {
    waitTime = CALCULATE_TIME_ERROR_UPGRADE_END_RESPONSE_DELAY_MS;
  } else {
    // Even when we are told to upgrade immediately, we want to insure there
    // is a chance for the APS retries and ZCL response to get back to their
    // senders.
    if (waitTime < IMMEDIATE_UPGRADE_DELAY_MS) {
      otaPrintln("Adding %d ms. delay for immediate upgrade.",
                 IMMEDIATE_UPGRADE_DELAY_MS);
      waitTime = IMMEDIATE_UPGRADE_DELAY_MS;
    }
  }
  sl_zigbee_af_ota_client_pre_bootload_cb(myEndpoint,
                                          serverEndpoint,
                                          SL_ZIGBEE_ZIGBEE_COORDINATOR_ADDRESS);
  // Expect at this point waitTime != 0
  setTimer(waitTime);
  sl_zigbee_af_core_flush();
  otaPrintln("Countdown to upgrade: %d ms", waitTime);
  sl_zigbee_af_core_flush();
  recordUpgradeStatus(BOOTLOAD_STATE_COUNTDOWN_TO_UPGRADE);
  return SL_ZIGBEE_ZCL_STATUS_SUCCESS;
}

static bool calculateTimer(uint32_t currentTime,
                           uint32_t targetTime,
                           uint32_t* returnTimeMs)
{
  uint32_t timeOut = 0;
  bool validWaitTime = true;

  if (targetTime < currentTime) {
    otaPrintln("%s: invalid offset currentTime(0x%08X) > upgradeTime(0x%08X)",
               "Error",
               currentTime,
               targetTime);
    return false;
  } else {
    timeOut = targetTime - currentTime;
    otaPrintln("OTA Cluster: wait for %d s", timeOut);
  }
  otaPrintln("RXed timeOut 0x%08X s, MAX timeOut 0x%08X s",
             timeOut,
             TIMEOUT_MAX_WAIT_TIME_MS >> 10);   // divide by ~1000
                                                // save flash by doing a bit shift
  timeOut *= MILLISECOND_TICKS_PER_SECOND;

  if (timeOut > TIMEOUT_MAX_WAIT_TIME_MS) {
    timeOut = TIMEOUT_MAX_WAIT_TIME_MS;
  }
  *returnTimeMs = timeOut;
  return validWaitTime;
}

static void runUpgrade(void)
{
  sl_zigbee_af_core_flush();
  otaPrintln("Applying upgrade");
  sl_zigbee_af_core_flush();

  sl_zigbee_af_ota_client_bootload_cb(&currentDownloadFile);

  // If we returned, then something is wrong with the upgrade.
  // It is expected that an invalid image file is deleted to prevent it
  // from being used a subsequent time.
  queryNextImage(DELAY_BEFORE_SEND_QUERY,
                 false);  // query error?
}

static void updateDownloadedZigbeeStackVersionAttribute(void)
{
#if defined(ZCL_USING_OTA_BOOTLOAD_CLUSTER_DOWNLOADED_ZIGBEE_STACK_VERSION_ATTRIBUTE)
  uint16_t downloadedZigbeeStackVersion = 0;
  if (sli_zigbee_af_ota_storage_get_zigbee_stack_version(&currentDownloadFile, &downloadedZigbeeStackVersion) != SL_ZIGBEE_AF_OTA_STORAGE_SUCCESS) {
    downloadedZigbeeStackVersion = 0xFFFF;
  }
  (void) sl_zigbee_af_write_attribute(myEndpoint,
                                      ZCL_OTA_BOOTLOAD_CLUSTER_ID,
                                      ZCL_DOWNLOADED_ZIGBEE_STACK_VERSION_ATTRIBUTE_ID,
                                      CLUSTER_MASK_CLIENT,
                                      (uint8_t*)&downloadedZigbeeStackVersion,
                                      ZCL_INT16U_ATTRIBUTE_TYPE);
#endif //defined(ZCL_USING_OTA_BOOTLOAD_CLUSTER_DOWNLOADED_ZIGBEE_STACK_VERSION_ATTRIBUTE)
}

static void updateImageTypeIdAttribute(uint16_t imageTypeId)
{
#if defined(ZCL_USING_OTA_BOOTLOAD_CLUSTER_IMAGE_TYPE_ID_ATTRIBUTE)
  (void) sl_zigbee_af_write_attribute(myEndpoint,
                                      ZCL_OTA_BOOTLOAD_CLUSTER_ID,
                                      ZCL_IMAGE_TYPE_ID_ATTRIBUTE_ID,
                                      CLUSTER_MASK_CLIENT,
                                      (uint8_t*)&imageTypeId,
                                      ZCL_INT16U_ATTRIBUTE_TYPE);
#endif //defined(ZCL_USING_OTA_BOOTLOAD_CLUSTER_IMAGE_TYPE_ID_ATTRIBUTE)
}

// Sends an image block request for a file the server should
// not have.  Test harness only (test case 9.5.6 - Missing File)
void sli_zigbee_af_send_image_block_request_test(SL_CLI_COMMAND_ARG)
{
  if (currentBootloadState != BOOTLOAD_STATE_NONE) {
    otaPrintln("Image block request test only works when state is BOOTLOAD_STATE_NONE");
    return;
  }

  updateCurrentOffset(100);

  // Values from the test spec.
  currentDownloadFile.manufacturerId = 0xFFF0;
  currentDownloadFile.imageTypeId    = 0x0000;
  currentDownloadFile.firmwareVersion = 0xFFFFFFF0;
  sendMessage(ZCL_IMAGE_BLOCK_REQUEST_COMMAND_ID,
              0,   // upgrade end status (ignored)
              0);  // timer
}

void sli_zigbee_af_set_page_request(bool pageRequestOn)
{
  usePageRequest = pageRequestOn;
}

bool sli_zigbee_af_using_page_request(void)
{
  return usePageRequest;
}

sli_zigbee_upgrade_activation_policy_t getUpgradeActivationPolicy()
{
  sli_zigbee_upgrade_activation_policy_t upgradeActivationPolicy = SERVER_ACTIVATION;

#if defined(ZCL_USING_OTA_BOOTLOAD_CLUSTER_UPGRADE_ACTIVATION_POLICY_ATTRIBUTE)
  // SE 1.2b OTA updates - 15-0324-02
  // 11.10.12 - if the UpgradeTime is non-0xFFFFFFFF (begin timer) and the
  // upgradeActivationPolicy is 0x01 (out-of-band activation only), the client
  // shall send back a DefaultResponse of NOT_AUTHORIZED
  uint8_t dataType = ZCL_ENUM8_ATTRIBUTE_TYPE;
  sl_zigbee_af_read_attribute(myEndpoint,
                              ZCL_OTA_BOOTLOAD_CLUSTER_ID,
                              ZCL_UPGRADE_ACTIVATION_POLICY_ATTRIBUTE_ID,
                              CLUSTER_MASK_CLIENT,
                              (uint8_t*)&upgradeActivationPolicy,
                              sizeof(uint8_t),
                              &dataType);
#endif // ZCL_USING_OTA_BOOTLOAD_CLUSTER_UPGRADE_ACTIVATION_POLICY_ATTRIBUTE

  return upgradeActivationPolicy;
}

sli_zigbee_upgrade_timeout_policy_t getUpgradeTimeoutPolicy()
{
  sli_zigbee_upgrade_timeout_policy_t upgradeTimeoutPolicy = UPGRADE_AFTER_TIMEOUT;

#if defined(ZCL_USING_OTA_BOOTLOAD_CLUSTER_UPGRADE_TIMEOUT_POLICY_ATTRIBUTE)
  // SE 1.2b OTA updates - 15-0324-02
  // 11.10.13
  //
  // if sli_zigbee_upgrade_activation_policy_t is SERVER_ACTIVATION and sli_zigbee_upgrade_timeout_policy_t is
  // UPGRADE_AFTER_TIMEOUT, then activate the image after timing out, as normal
  //
  // if sli_zigbee_upgrade_activation_policy_t is SERVER_ACTIVATION and sli_zigbee_upgrade_timeout_policy_t is
  // NO_UPGRADE_AFTER_TIMEOUT, then do not activate the image after timeout
  //
  // if sli_zigbee_upgrade_activation_policy_t is OUT_OF_BAND_ACTIVATION and
  // sli_zigbee_upgrade_timeout_policy_t is UPGRADE_AFTER_TIMEOUT, then retry mechanisms and
  // timeouts are manufacturer specific (we currently do nothing)
  //
  // if sli_zigbee_upgrade_activation_policy_t is OUT_OF_BAND_ACTIVATION and
  // sli_zigbee_upgrade_timeout_policy_t is NO_UPGRADE_AFTER_TIMEOUT, then the image won't be
  // activated and the server shouldn't even be queried for whether to activate
  uint8_t dataType = ZCL_ENUM8_ATTRIBUTE_TYPE;
  sl_zigbee_af_read_attribute(myEndpoint,
                              ZCL_OTA_BOOTLOAD_CLUSTER_ID,
                              ZCL_UPGRADE_TIMEOUT_POLICY_ATTRIBUTE_ID,
                              CLUSTER_MASK_CLIENT,
                              (uint8_t*)&upgradeTimeoutPolicy,
                              sizeof(uint8_t),
                              &dataType);
#endif // ZCL_USING_OTA_BOOTLOAD_CLUSTER_UPGRADE_ACTIVATION_POLICY_ATTRIBUTE

  return upgradeTimeoutPolicy;
}

void sl_zigbee_af_ota_server_send_upgrade_request()
{
  sendMessage(ZCL_UPGRADE_END_REQUEST_COMMAND_ID,
              SL_ZIGBEE_ZCL_STATUS_SUCCESS,
              SL_ZIGBEE_AF_RUN_UPGRADE_REQUEST_DELAY_MS);
}

void sl_zigbee_af_ota_client_set_ignore_non_trust_center(bool ignoreNonTc)
{
  if (ignoreNonTrustCenter != ignoreNonTc) {
    ignoreNonTrustCenter = ignoreNonTc;
    sli_zigbee_af_ota_client_stop();
  } // ignore otherwise.
}

bool sl_zigbee_af_ota_client_get_ignore_non_trust_center()
{
  return ignoreNonTrustCenter;
}

void sl_zigbee_af_set_disable_ota_downgrades(bool isDisabled)
{
#ifdef ADAPTIV_LIGHT
  disableOtaDowngrades = false;//JGRisDisabled;
#else  // ADAPTIV_LIGHT
  disableOtaDowngrades = isDisabled;
#endif // ADAPTIV_LIGHT
}

bool sl_zigbee_af_get_disable_ota_downgrades()
{
  return disableOtaDowngrades;
}

uint32_t sl_zigbee_af_ota_cluster_client_command_parse(sl_service_opcode_t opcode,
                                                       sl_service_function_context_t *context)
{
  (void)opcode;

  sl_zigbee_af_cluster_command_t *cmd = (sl_zigbee_af_cluster_command_t *)context->data;
  sl_zigbee_af_zcl_request_status_t status = SL_ZIGBEE_ZCL_STATUS_UNSUP_COMMAND;
  status = sl_zigbee_af_ota_client_incoming_message_raw_cb(cmd);

  return status;
}
