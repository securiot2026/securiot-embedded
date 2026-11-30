#include "local_alert.h"

#include <Adafruit_NeoPixel.h>
#include <Arduino.h>

#include "alert_state.h"
#include "button_state.h"
#include "led_pattern.h"

namespace {

// GPIO assignments, must stay in sync with docs/PINOUT.md.
// GPIO4 is the AI-Thinker board's onboard flash LED pad, reused here to
// drive an external WS2812 status LED instead: same pin, same zero extra
// GPIO cost, but color-coded status (blue/green/red) instead of a plain
// white flash. The onboard flash LED itself is not usable in parallel,
// driving GPIO4 as WS2812 data overrides it, see docs/WIRING.md.
const int kBuzzerPin = 2;
const int kRgbLedPin = 4;
const int kNumPixels = 1;

struct BuzzerNote {
    unsigned int hz;
    uint32_t durationMs;
};

// Original arcade arpeggio; zero-frequency entries separate the notes.
constexpr BuzzerNote kBuzzerMelody[] = {
    {2093, 90}, {0, 25}, {2637, 90}, {0, 25}, {3136, 110},
    {0, 35}, {2349, 90}, {0, 25}, {3520, 170},
};
constexpr uint32_t kAlertMelodyMs = 660;
const unsigned int kBuzzerResolutionBits = 8;

// Keeps current draw low on a 5V rail already shared with 3 servos, still
// plenty visible indoors at the detection range this project targets.
const uint8_t kBrightness = 40;

Adafruit_NeoPixel g_pixel(kNumPixels, kRgbLedPin, NEO_GRB + NEO_KHZ800);

AlertState g_state;

// What the device is doing, set by the indicate* functions below. CONNECTED
// means "show the composed alert colors" (manual light, rule light, alert, idle).
LedSystem g_system = LED_SYSTEM_CONNECTING;

// Long-press overlay from reset_button.cpp, shown on top of every system state.
ButtonPhase g_buttonPhase = BUTTON_PHASE_IDLE;
uint32_t g_buttonHeldMs = 0;

// Last values written to the hardware, so a call that changes nothing does not
// repaint the pixel or rewrite the buzzer tone.
Rgb g_lastLed = {0, 0, 0};
bool g_lastLedValid = false;
bool g_buzzerRequested = false;
uint32_t g_buzzerStartedMs = 0;
unsigned int g_lastBuzzerHz = 0;
Hold g_alertMelody;
Hold g_presenceAlarm;
constexpr uint32_t kPresenceAlarmMs = 10000;
constexpr uint32_t kPresenceFlashMs = 500;
constexpr uint32_t kPresenceMelodyPeriodMs = 800;

unsigned int melodyFrequency(uint32_t elapsedMs) {
    for (const auto &note : kBuzzerMelody) {
        if (elapsedMs < note.durationMs) return note.hz;
        elapsedMs -= note.durationMs;
    }
    return 0;
}

void paintPixel(const Rgb &c) {
    g_pixel.setPixelColor(0, g_pixel.Color(c.r, c.g, c.b));
    g_pixel.show();
}

// The only place that touches the pixel and the buzzer. computeOutputs()
// composes manual holds, rule effects, the generic alert and the idle color,
// ledPatternColor() puts the system state and the button overlay on top.
// Hardware is only written when the result changed (or `force` is set).
void applyOutputs(uint32_t nowMs, bool force) {
    const Outputs o = computeOutputs(g_state, nowMs);

    LedInput in;
    in.system = g_system;
    in.button = g_buttonPhase;
    in.heldMs = g_buttonHeldMs;
    in.composed = o.led;
    const bool presence = g_presenceAlarm.isActive(nowMs);
    const uint32_t presenceElapsed = nowMs - g_presenceAlarm.startMs;
    const Rgb color = presence && g_system == LED_SYSTEM_CONNECTED &&
        g_buttonPhase == BUTTON_PHASE_IDLE
        ? ((presenceElapsed / kPresenceFlashMs) % 2 == 0
            ? Rgb{255, 0, 0} : Rgb{255, 255, 255})
        : ledPatternColor(in, nowMs);

    if (force || !g_lastLedValid || color != g_lastLed) {
        paintPixel(color);
        g_lastLed = color;
        g_lastLedValid = true;
    }
    const bool requested = o.buzzer || g_alertMelody.isActive(nowMs);
    if (requested && !g_buzzerRequested) g_buzzerStartedMs = nowMs;
    g_buzzerRequested = requested;
    const unsigned int hz = presence
        ? melodyFrequency(presenceElapsed % kPresenceMelodyPeriodMs)
        : requested ? melodyFrequency(nowMs - g_buzzerStartedMs) : 0;
    if (force || hz != g_lastBuzzerHz) {
        ledcWriteTone(kBuzzerPin, hz);
        g_lastBuzzerHz = hz;
    }
}

} // namespace

void alertInit() {
    g_pixel.begin();
    g_pixel.setBrightness(kBrightness);

    // The ESP32 Arduino core has no AVR-style tone()/noTone(), LEDC drives
    // the buzzer directly. Attached before the first applyOutputs() writes it.
    ledcAttach(kBuzzerPin, kBuzzerMelody[0].hz, kBuzzerResolutionBits);
    ledcWriteTone(kBuzzerPin, 0);
    indicateWifiConnecting();
}

void triggerLocalAlert() {
    const uint32_t now = millis();
    if (!g_state.alert && !g_alertMelody.isActive(now)) g_alertMelody.set(now, kAlertMelodyMs);
    g_state.alert = true;
    applyOutputs(now, false);
}

void triggerPresenceAlarm() {
    const uint32_t now = millis();
    if (g_presenceAlarm.isActive(now)) return;
    g_presenceAlarm.set(now, kPresenceAlarmMs);
    applyOutputs(now, false);
}

void clearLocalAlert() {
    // Only the generic alert flag is cleared. Manual light/buzzer holds and
    // rule effects have their own timers, so they are NOT cancelled here
    // (audit G4, D-05).
    g_state.alert = false;
    applyOutputs(millis(), false);
}

void setManualLight(bool on, const char *colorName, uint32_t ttlMs) {
    uint32_t now = millis();
    if (on) {
        g_state.manualLightColor = colorFromName(colorName, Rgb{255, 255, 255});
        g_state.manualLight.set(now, ttlMs == 0 ? kManualHoldTtlMs : ttlMs);
    } else {
        g_state.manualLight.clear();
    }
    applyOutputs(now, false);
}

void setManualBuzzer(bool on, uint32_t ttlMs) {
    uint32_t now = millis();
    if (on) {
        g_state.manualBuzzer.set(now, ttlMs == 0 ? kManualHoldTtlMs : ttlMs);
    } else {
        g_state.manualBuzzer.clear();
    }
    applyOutputs(now, false);
}

void applyRuleLight(bool on, const char *colorName) {
    uint32_t now = millis();
    if (on) {
        g_state.ruleLightColor = colorFromName(colorName, Rgb{255, 0, 0});
        g_state.ruleLight.set(now, kRuleEffectMs);
    } else {
        g_state.ruleLight.clear();
    }
    applyOutputs(now, false);
}

void applyRuleBuzzer(bool on) {
    uint32_t now = millis();
    if (on) {
        g_state.ruleBuzzer.set(now, kRuleEffectMs);
    } else {
        g_state.ruleBuzzer.clear();
    }
    applyOutputs(now, false);
}

void alertTick() {
    applyOutputs(millis(), false);
}

void indicateWifiConnecting() {
    g_system = LED_SYSTEM_CONNECTING;
    applyOutputs(millis(), false);
}

void indicateWifiConnected() {
    // Idle color is green; force the repaint so a held manual light is
    // reasserted after a Wi-Fi reconnect painted the status colors over it.
    g_state.idleColor = Rgb{0, 255, 0};
    g_system = LED_SYSTEM_CONNECTED;
    applyOutputs(millis(), true);
}

void indicatePortalActive(bool credentialsAccepted, int apClients) {
    // Non-blocking, no delay(). Refreshed on every loop() iteration while the
    // portal is active, which is what makes the pulse animate.
    g_system = ledSystemForPortal(credentialsAccepted, apClients);
    applyOutputs(millis(), false);
}

void indicateButtonProgress(ButtonPhase phase, uint32_t heldMs) {
    g_buttonPhase = phase;
    g_buttonHeldMs = heldMs;
    applyOutputs(millis(), false);
}

void indicateOtaActive() {
    g_system = LED_SYSTEM_OTA;
    applyOutputs(millis(), true);
}

void indicateFatalError() {
    g_system = LED_SYSTEM_FATAL;
    while (true) {
        applyOutputs(millis(), false);
        delay(10);
    }
}
