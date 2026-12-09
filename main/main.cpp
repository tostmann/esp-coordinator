#include "esp_log.h"
#include "esp_system.h"
#include "esp_attr.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "app.h"
#include "ncp_restart.h"
#include "netcfg.h"
#include "coordid.h"
#include "boot_guard.h"
#include "sdkconfig.h"
#include "driver/gpio.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "nvs.h"

// NCP_RESET options 1/2 (NVRAM erase / factory reset) cannot erase flash
// inline: any multi-sector flash erase while the 802.15.4 radio is active
// freezes the chip (cache-disabled stall — observed live 2026-06-05 with
// both zb_nvram_erase() and a raw esp_partition_erase_range from the
// rst_dly task; the whole NCP pump dies, only a power-cycle recovers).
// Instead the reset handler parks the request in RTC-noinit RAM (survives
// esp_restart(), zero flash ops pre-reset) and we execute the erase HERE,
// before the ZBOSS stack / radio starts and flash access is uncontended.
RTC_NOINIT_ATTR uint32_t g_pending_ncp_erase;
#define NCP_ERASE_MAGIC 0xFAC70000u  // low byte = reset options

static void handle_pending_erase(void)
{
    if ((g_pending_ncp_erase & 0xFFFFFF00u) != NCP_ERASE_MAGIC) {
        g_pending_ncp_erase = 0;  // power-on garbage — normalize
        return;
    }
    uint8_t options = g_pending_ncp_erase & 0xFFu;
    g_pending_ncp_erase = 0;
    if (options == 1 || options == 2) {
        const esp_partition_t* zb = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_FAT, "zb_storage");
        if (zb) esp_partition_erase_range(zb, 0, zb->size);
    }
#if CONFIG_NCP_ESPHOME
    // ESPHome build: "nvs" is ESPHome's and already mounted, so it is never
    // deinit'd or erased here. CONFIG_NCP_BACKUP_NVS_PARTITION ("zb_nvs") is
    // never mounted: it only keeps the 40 KB backup format. A factory reset
    // (options 2) erases it, plus the two namespaces the firmware keeps in
    // ESPHome's NVS (coordid, restore_pend).
    if (options == 1 || options == 2) {
        coordid_clear();
    }
    if (options == 2) {
        const esp_partition_t* own = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, CONFIG_NCP_BACKUP_NVS_PARTITION);
        if (own) esp_partition_erase_range(own, 0, own->size);
        nvs_handle_t h;
        if (nvs_open("restore_pend", NVS_READWRITE, &h) == ESP_OK) {
            nvs_erase_all(h);
            nvs_commit(h);
            nvs_close(h);
        }
    }
#else
    if (options == 1) {
        // Feature 1: options==1 erases only zb_storage; the coordid "formed"
        // marker in the nvs partition would survive and later mis-fire the
        // silent-wipe alarm on the next factory-blank boot, even though THIS
        // reset was intentional. Drop the marker. (options==2 erases the whole
        // nvs partition below, taking the coordid namespace with it — no action
        // needed there.) NVS is not yet initialized here (app::init runs later),
        // so bring it up just to clear, then deinit to leave the existing
        // ordering intact for app::init's own nvs_flash_init().
        if (nvs_flash_init() == ESP_OK) {
            coordid_clear();
            nvs_flash_deinit();
        }
    }
    if (options == 2) {
        // wifi-coex: a factory reset must NOT deprovision the WiFi STA creds.
        // The raw erase below wipes the whole nvs partition — on this variant
        // that includes the "netcfg" namespace, and a creds-less boot lands in
        // Mode A (Improv-only, no WiFi, no TCP): a z2m factory reset over TCP
        // would permanently cut its own link, recoverable only by USB
        // re-provisioning. Factory reset means "forget the ZIGBEE network",
        // so: lift the creds out, erase, put them back. Best-effort — if NVS
        // can't be read (corrupt), the erase still proceeds (matching the old
        // behavior) and the device falls back to Mode A provisioning.
        char ssid[NETCFG_SSID_MAXLEN] = {0};
        char psk[NETCFG_PSK_MAXLEN]   = {0};
        bool have_creds = false;
        if (nvs_flash_init() == ESP_OK) {
            have_creds = (netcfg_load(ssid, sizeof(ssid), psk, sizeof(psk)) == ESP_OK);
            nvs_flash_deinit();   // drop cached page state before the raw erase
        }
        const esp_partition_t* nvs = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, "nvs");
        if (nvs) esp_partition_erase_range(nvs, 0, nvs->size);
        if (have_creds && nvs_flash_init() == ESP_OK) {
            netcfg_persist(ssid, psk);
            // leave NVS initialized — app::init's nvs_flash_init is a no-op then
        }
    }
#endif
}

// WEDGE-1 boot guard implementation — see boot_guard.h for the design.
// Breadcrumb layout: bits[31:8] = magic 0xB007BC, bits[7:0] = consecutive
// early-boot failure count. RTC-noinit survives esp_restart / watchdog
// resets; after a true power-on the magic check fails and we start fresh
// (a power cycle deserves a clean ZBOSS attempt anyway).
RTC_NOINIT_ATTR static uint32_t g_boot_breadcrumb;
#define BOOT_BC_MAGIC      0xB007BC00u
#define BOOT_BC_MAGIC_MASK 0xFFFFFF00u
#define BOOT_FAIL_LIMIT    3
#define BOOT_DEADLINE_US   (30 * 1000 * 1000)

namespace boot_guard {

static bool s_safe_mode = false;
static esp_timer_handle_t s_deadline = nullptr;

static void deadline_cb(void*)
{
    // ZBOSS never reached SKIP_STARTUP within the deadline: the early-init
    // hang class. Reboot so the failure count can accumulate; after
    // BOOT_FAIL_LIMIT of these the next boot enters safe mode.
    ESP_LOGE("BOOT", "boot guard: ZBOSS init deadline expired, restarting");
    // esp_restart(), not ncp_restart(): this runs in the esp_timer task, and
    // ESPHome's reboot path (ncp_host_restart) waits there for up to 5 s,
    // which esp_timer callbacks must not do. A boot-guard recovery needs no
    // shutdown hooks.
    esp_restart();
}

void init()
{
    uint32_t fails = 0;
    if ((g_boot_breadcrumb & BOOT_BC_MAGIC_MASK) == BOOT_BC_MAGIC) {
        fails = g_boot_breadcrumb & 0xFFu;
    }
    ESP_LOGI("BOOT", "boot guard: early-boot failure count %u", (unsigned)fails);

    if (fails >= BOOT_FAIL_LIMIT) {
        // Safe mode is STICKY: the count is kept, so warm resets (including
        // the reset a host's serial-port open pulses on USB-Serial-JTAG)
        // land right back here — a stable, diagnosable state. Exits:
        //  - host NCP_RESET command (supervised restart; clears the count,
        //    optionally factory-erasing the NVRAM the stack chokes on),
        //  - a true power cycle (RTC magic check fails),
        //  - the 10 min self-heal timer below (unattended sticks retry a
        //    normal start eventually in case the cause was transient).
        s_safe_mode = true;
        ESP_LOGE("BOOT", "boot guard: entering SAFE MODE (no ZBOSS)");
        const esp_timer_create_args_t heal_args = {
            // esp_restart() for the same reason as deadline_cb.
            .callback = [](void*) { boot_guard::clear(); esp_restart(); },
            .arg = nullptr,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "bootheal",
            .skip_unhandled_events = true,
        };
        esp_timer_handle_t heal = nullptr;
        if (esp_timer_create(&heal_args, &heal) == ESP_OK) {
            esp_timer_start_once(heal, 10ULL * 60 * 1000 * 1000);
        }
        return;
    }

    // Assume failure; mark_zboss_alive() clears this when the stack is up.
    g_boot_breadcrumb = BOOT_BC_MAGIC | (fails + 1u);

    const esp_timer_create_args_t args = {
        .callback = deadline_cb,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "bootguard",
        .skip_unhandled_events = true,
    };
    if (esp_timer_create(&args, &s_deadline) == ESP_OK) {
        esp_timer_start_once(s_deadline, BOOT_DEADLINE_US);
    }
}

bool safe_mode()
{
    return s_safe_mode;
}

void mark_zboss_alive()
{
    g_boot_breadcrumb = BOOT_BC_MAGIC | 0u;
    if (s_deadline) {
        esp_timer_stop(s_deadline);
    }
}

void clear()
{
    g_boot_breadcrumb = BOOT_BC_MAGIC | 0u;
}

void cancel()
{
    // Not a failed boot, and there is no ZBOSS milestone to wait for (Mode A /
    // provisioning). Clear the breadcrumb and stop the deadline so the 30 s
    // timer never reboots a healthy non-ZBOSS boot.
    g_boot_breadcrumb = BOOT_BC_MAGIC | 0u;
    if (s_deadline) {
        esp_timer_stop(s_deadline);
    }
}

}  // namespace boot_guard

// The XIAO RF-antenna-switch handling below is ESP32-C6-only. Both branches
// reconfigure GPIO3 and GPIO14, and on the ESP32-C5 GPIO14 is USB_D+ —
// reconfiguring it as a GPIO disables the USB-Serial/JTAG controller that
// carries the NCP link (and the flash path). On the C5 these pins are
// therefore left untouched in their reset state, so USB stays alive.
#if CONFIG_IDF_TARGET_ESP32C6
#if CONFIG_NCP_XIAO_EXT_ANTENNA
// Seeed XIAO ESP32-C6 RF antenna switch (pins NOT on the module header):
// GPIO3 low powers the switch (it drives the gate of a P-MOSFET in the
// switch supply), GPIO14 selects the antenna (low = internal ceramic,
// high = external U.FL). Sequence and the 100 ms settle delay follow
// Seeed's reference code (wiki "XIAO ESP32C6 Getting
// Started"; pin names WIFI_ENABLE/WIFI_ANT_CONFIG in arduino-esp32
// variants/XIAO_ESP32C6/pins_arduino.h). Runs before the ZBOSS stack starts,
// so the radio only ever transmits on the selected antenna.
static void select_external_antenna(void)
{
    gpio_config_t io = {};
    io.pin_bit_mask = (1ULL << GPIO_NUM_3) | (1ULL << GPIO_NUM_14);
    // INPUT_OUTPUT (not plain OUTPUT) so the level can be read back for the
    // debug log below — push-pull drive is identical.
    io.mode = GPIO_MODE_INPUT_OUTPUT;
    // R21 needs about 0.33 mA; the weakest drive is enough (as in
    // rf_switch_default below).
    gpio_set_drive_capability(GPIO_NUM_3, GPIO_DRIVE_CAP_0);
    gpio_config(&io);
    gpio_set_level(GPIO_NUM_3, 0);   // power the RF switch
    vTaskDelay(pdMS_TO_TICKS(100));
    gpio_set_level(GPIO_NUM_14, 1);  // external antenna
    ESP_LOGI("ANT", "ext antenna selected: GPIO3=%d GPIO14=%d",
             gpio_get_level(GPIO_NUM_3), gpio_get_level(GPIO_NUM_14));
}
#elif !CONFIG_NCP_ESPHOME
// Default build (the ESPHome build leaves GPIO3/GPIO14 to the component's
// antenna options). Seeed XIAO ESP32-C6 (schematic
// XIAO_ESP32_C6_v1.0_SCH_260114, p. 5): RF from the chip (802.15.4 and
// Wi-Fi) runs through an FM8625H switch whose supply is gated by a
// P-MOSFET. GPIO3 drives its gate, pulled up to 3V3 by R21 (10K): high or
// floating = switch unpowered, low = powered
// ("RF Switch Power: 0: ON, 1: OFF"). GPIO14 is the antenna select, pulled
// down by R24 (5.1K): low = RF1 = the on-board chip antenna. With the switch
// unpowered the radio still works, but much weaker (issue #24; bench
// 2026-12-09, one XIAO and one peer: the XIAO received the peer at -62 dBm
// with GPIO3 as an input and at -41 dBm with GPIO3 low, and the peer's LQI
// for the XIAO rose from 66-71 to 153).
//
// This one image runs on every ESP32-C6 board, so GPIO3 is driven only when
// both board resistors show: read with the internal pull-down GPIO3 must stay
// high (10K against the ~45K pull), read with the internal pull-up GPIO14 must
// stay low (5.1K against ~45K). A floating pin follows the internal pull and
// fails the check. If the internal pull-down is much stronger than typical,
// the check fails on a XIAO too and the switch stays unpowered, as before. On
// a board that does not show both levels, both pins are left as high-impedance
// inputs without pulls, as after reset. GPIO3 is driven with the weakest drive
// strength and released again if it does not read back low, so a false match
// does not fight a stronger driver on that pin. GPIO14 is never driven, so
// R24 keeps the on-board antenna selected.
#if CONFIG_NCP_XIAO_RF_SWITCH_DETECT &&                                     \
    !(CONFIG_NCP_UART_TRANSPORT &&                                          \
      (CONFIG_NCP_UART_TX_GPIO == 3 || CONFIG_NCP_UART_TX_GPIO == 14 ||     \
       CONFIG_NCP_UART_RX_GPIO == 3 || CONFIG_NCP_UART_RX_GPIO == 14))
#define XIAO_RF_SWITCH_DETECT 1
#else
#define XIAO_RF_SWITCH_DETECT 0  // option off, or an NCP UART pin is GPIO3/GPIO14
#endif

static void rf_switch_default(void)
{
    gpio_config_t io = {};
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_DISABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
#if XIAO_RF_SWITCH_DETECT
    io.pin_bit_mask = 1ULL << GPIO_NUM_3;
    io.pull_down_en = GPIO_PULLDOWN_ENABLE;
    gpio_config(&io);
    io.pin_bit_mask = 1ULL << GPIO_NUM_14;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    gpio_config(&io);
    io.pull_up_en = GPIO_PULLUP_DISABLE;
    esp_rom_delay_us(1000);
    int hits = 0;
    for (int i = 0; i < 4; ++i) {
        if (gpio_get_level(GPIO_NUM_3) == 1 && gpio_get_level(GPIO_NUM_14) == 0) {
            ++hits;
        }
        esp_rom_delay_us(100);
    }
    bool xiao = (hits == 4);
#endif
    io.pin_bit_mask = (1ULL << GPIO_NUM_3) | (1ULL << GPIO_NUM_14);
    gpio_config(&io);  // both plain inputs, no pulls
#if XIAO_RF_SWITCH_DETECT
    if (xiao) {
        // Output latch low before the output is enabled: no high glitch.
        gpio_set_level(GPIO_NUM_3, 0);
        // R21 needs about 0.33 mA; the weakest drive limits a false match.
        gpio_set_drive_capability(GPIO_NUM_3, GPIO_DRIVE_CAP_0);
        io.pin_bit_mask = 1ULL << GPIO_NUM_3;
        // INPUT_OUTPUT so the pad level can be read back
        io.mode = GPIO_MODE_INPUT_OUTPUT;
        gpio_config(&io);  // power the RF switch
        esp_rom_delay_us(100);
        if (gpio_get_level(GPIO_NUM_3) != 0) {
            // Something stronger than R21 holds GPIO3 high: not a XIAO.
            io.mode = GPIO_MODE_INPUT;
            gpio_config(&io);
            xiao = false;
        }
    }
    ESP_LOGI("ANT", "XIAO RF switch %s (%d/4): GPIO3=%d GPIO14=%d",
             xiao ? "found, powered" : "not powered", hits,
             gpio_get_level(GPIO_NUM_3), gpio_get_level(GPIO_NUM_14));
#endif
}
#endif
#endif  // CONFIG_IDF_TARGET_ESP32C6

#if CONFIG_NCP_ESPHOME
// ESPHome build: the component (esphome/components/zboss_ncp) runs this on a
// task of its own; it does not return while the NCP runs.
extern "C" void zboss_ncp_main(void)
#else
extern "C" void app_main(void)
#endif
{
    // Reset-cause forensics (free under LOG_NONE): some boards' eFuses
    // suppress the ROM's rst:0x banner, making brownouts, panics and
    // watchdog resets indistinguishable from clean boots on a console.
    // ESP_RST_: 1=poweron 3=sw 4=panic 5=int_wdt 6=task_wdt 7=other_wdt
    // 9=brownout 11=usb.
    ESP_LOGI("BOOT", "reset reason: %d", (int)esp_reset_reason());

    boot_guard::init();
    handle_pending_erase();
#if CONFIG_IDF_TARGET_ESP32C6
#if CONFIG_NCP_XIAO_EXT_ANTENNA
    select_external_antenna();
#elif !CONFIG_NCP_ESPHOME
    // Not in the ESPHome build: there GPIO3/14 stay untouched unless the
    // config asks for the antenna (external_antenna: above, or antenna:).
    rf_switch_default();
#endif
#endif  // CONFIG_IDF_TARGET_ESP32C6
#if CONFIG_NCP_ESPHOME
    // No abort(): that would boot-loop the whole device, OTA included.
    esp_err_t err = app::init();
    if (err == ESP_OK) {
        err = app::start();
    }
    ESP_LOGE("BOOT", "NCP stopped: %s", esp_err_to_name(err));
#else
    ESP_ERROR_CHECK(app::init());
    ESP_ERROR_CHECK(app::start());
#endif
}
