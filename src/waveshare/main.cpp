#include <Arduino.h>
#include <Arduino_GFX_Library.h>
#include <ESP_I2S.h>
#include <Wire.h>
#include <lvgl.h>
#include <XPowersLib.h>
#include <math.h>

#include "Pet_v2.h"
#include "Storage_v2.h"

namespace {
constexpr int screenSize = 466;
constexpr uint8_t touchAddress = 0x5a;
constexpr uint8_t pmuAddress = 0x34;
constexpr uint8_t codecAddress = 0x18;
constexpr uint32_t saveInterval = 30000;
constexpr uint32_t telemetryInterval = 10000;
constexpr uint32_t buttonDebounceMs = 35;
constexpr uint32_t audioSampleRate = 16000;

Arduino_ESP32QSPI bus(12, 38, 4, 5, 6, 7);
Arduino_CO5300 panel(&bus, 39, 0, screenSize, screenSize, 6, 0, 0, 0);
I2SClass audio;
XPowersPMU power;
lv_color_t drawBuffer[screenSize * 20];
lv_disp_draw_buf_t drawBufferDescriptor;
lv_disp_drv_t displayDriver;
lv_indev_drv_t touchDriver;
PetEngine pet;
lv_obj_t *statusLabel;
lv_obj_t *statsLabel;
lv_obj_t *petShape;
lv_obj_t *sleepLabel;
lv_obj_t *batteryLabel;
lv_obj_t *controlsLabel;
bool storageReady = false;
bool pmuReady = false;
bool audioReady = false;
bool dirty = false;
uint32_t lastUpdate = 0;
uint32_t lastSave = 0;
uint32_t lastTelemetry = 0;
uint32_t lastPmuPoll = 0;
bool bootStablePressed = false;
bool bootLastReading = false;
uint32_t bootChangedAt = 0;
uint8_t batteryPercent = 0;
uint16_t batteryMillivolts = 0;

bool codecWrite(uint8_t reg, uint8_t value) {
    Wire.beginTransmission(codecAddress);
    Wire.write(reg);
    Wire.write(value);
    return Wire.endTransmission(true) == 0;
}

bool initCodec() {
    const struct { uint8_t reg; uint8_t value; uint16_t waitMs; } init[] = {
        {0x00, 0x1f, 20}, {0x00, 0x00, 0}, {0x00, 0x80, 0},
        {0x01, 0x3f, 0}, {0x02, 0x00, 0}, {0x03, 0x10, 0},
        {0x04, 0x10, 0}, {0x05, 0x00, 0}, {0x06, 0x03, 0},
        {0x07, 0x00, 0}, {0x08, 0xff, 0}, {0x00, 0x80, 0},
        {0x09, 0x0c, 0}, {0x0a, 0x0c, 0}, {0x0d, 0x01, 0},
        {0x0e, 0x02, 0}, {0x12, 0x00, 0}, {0x13, 0x10, 0},
        {0x1c, 0x6a, 0}, {0x37, 0x08, 0}, {0x32, 0x8b, 0}
    };
    for (const auto &entry : init) {
        if (!codecWrite(entry.reg, entry.value)) {
            Serial.printf("[Audio] ES8311 register write failed: 0x%02x\n", entry.reg);
            return false;
        }
        if (entry.waitMs) delay(entry.waitMs);
    }
    return true;
}

bool initAudio() {
    audio.setPins(9, 45, 8, 10, 42);
    if (!audio.begin(I2S_MODE_STD, audioSampleRate, I2S_DATA_BIT_WIDTH_16BIT,
                     I2S_SLOT_MODE_STEREO, I2S_STD_SLOT_BOTH)) {
        Serial.println("[Audio] I2S initialization failed");
        return false;
    }
    if (!initCodec()) {
        audio.end();
        return false;
    }
    pinMode(46, OUTPUT);
    digitalWrite(46, HIGH);
    return true;
}

void playTone(uint16_t frequency, uint16_t durationMs) {
    if (!audioReady) return;
    constexpr size_t frames = 256;
    int16_t samples[frames * 2];
    const uint32_t totalFrames = audioSampleRate * durationMs / 1000;
    uint32_t writtenFrames = 0;
    while (writtenFrames < totalFrames) {
        const size_t count = min(frames, static_cast<size_t>(totalFrames - writtenFrames));
        for (size_t i = 0; i < count; ++i) {
            const float phase = 2.0f * PI * frequency * (writtenFrames + i) / audioSampleRate;
            const int16_t sample = static_cast<int16_t>(sinf(phase) * 5000.0f);
            samples[i * 2] = sample;
            samples[i * 2 + 1] = sample;
        }
        const size_t bytes = count * 2 * sizeof(int16_t);
        const size_t written = audio.write(reinterpret_cast<uint8_t *>(samples), bytes);
        if (written != bytes) {
            Serial.println("[Audio] I2S write failed");
            break;
        }
        writtenFrames += count;
    }
}

void flush(lv_disp_drv_t *driver, const lv_area_t *area, lv_color_t *pixels) {
    const uint32_t width = area->x2 - area->x1 + 1;
    const uint32_t height = area->y2 - area->y1 + 1;
#if LV_COLOR_16_SWAP
    panel.draw16bitBeRGBBitmap(area->x1, area->y1, &pixels->full, width, height);
#else
    panel.draw16bitRGBBitmap(area->x1, area->y1, &pixels->full, width, height);
#endif
    lv_disp_flush_ready(driver);
}

void roundArea(lv_disp_drv_t *, lv_area_t *area) {
    area->x1 &= ~1;
    area->y1 &= ~1;
    area->x2 |= 1;
    area->y2 |= 1;
}

void readTouch(lv_indev_drv_t *, lv_indev_data_t *data) {
    data->state = LV_INDEV_STATE_RELEASED;
    Wire.beginTransmission(touchAddress);
    Wire.write(0xd0);
    Wire.write(0x00);
    if (Wire.endTransmission(true) != 0) return;
    delayMicroseconds(500);
    if (Wire.requestFrom(touchAddress, static_cast<uint8_t>(10)) != 10) return;
    uint8_t frame[10];
    for (auto &byte : frame) byte = Wire.read();
    Wire.beginTransmission(touchAddress);
    Wire.write(0xd0);
    Wire.write(0x00);
    Wire.write(0xab);
    if (Wire.endTransmission(true) != 0) return;
    if (frame[6] != 0xab || !(frame[5] & 0x7f) || (frame[0] & 0x0f) != 6) return;
    const int x = (frame[1] << 4) | (frame[3] >> 4);
    const int y = (frame[2] << 4) | (frame[3] & 0x0f);
    if (x >= screenSize || y >= screenSize) return;
    data->point.x = screenSize - 1 - x;
    data->point.y = screenSize - 1 - y;
    data->state = LV_INDEV_STATE_PRESSED;
}

void refresh() {
    const PetData &data = pet.getData();
    const char *stages[] = {"Baby", "Child", "Adult", "Elder"};
    const char *stage = data.stage < PET_STAGE_COUNT ? stages[data.stage] : "Unknown";
    lv_label_set_text_fmt(statusLabel, "%s  |  %s  |  %lu min",
                          data.name.c_str(), stage, static_cast<unsigned long>(data.age_minutes));
    lv_label_set_text_fmt(statsLabel, "Food %u    Happy %u\nEnergy %u    Clean %u\nHealth %u",
                          data.hunger, data.happiness, data.energy, data.cleanliness, data.health);
    lv_label_set_text(sleepLabel, pet.isSleeping() ? "Wake" : "Sleep");
    lv_color_t color = data.health > 70 ? lv_palette_main(LV_PALETTE_GREEN) :
                       data.health > 30 ? lv_palette_main(LV_PALETTE_YELLOW) :
                                          lv_palette_main(LV_PALETTE_RED);
    lv_obj_set_style_bg_color(petShape, color, 0);
}

enum class Action { Feed, Play, Clean, Sleep };
void performAction(Action action) {
    switch (action) {
        case Action::Feed: pet.feed(); playTone(880, 80); break;
        case Action::Play: pet.play(); playTone(1175, 100); break;
        case Action::Clean: pet.clean(); playTone(988, 80); break;
        case Action::Sleep:
            pet.isSleeping() ? pet.wake() : pet.sleep();
            playTone(pet.isSleeping() ? 440 : 660, 100);
            break;
    }
    dirty = true;
    refresh();
}

void act(lv_event_t *event) {
    const auto action = static_cast<Action>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)));
    performAction(action);
}

lv_obj_t *button(const char *text, int x, int y, Action action) {
    lv_obj_t *obj = lv_btn_create(lv_scr_act());
    lv_obj_set_size(obj, 120, 42);
    lv_obj_align(obj, LV_ALIGN_TOP_MID, x, y);
    lv_obj_add_event_cb(obj, act, LV_EVENT_CLICKED,
                        reinterpret_cast<void *>(static_cast<uintptr_t>(action)));
    lv_obj_t *label = lv_label_create(obj);
    lv_label_set_text(label, text);
    lv_obj_center(label);
    return label;
}

void createUi() {
    lv_obj_t *screen = lv_scr_act();
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x101827), 0);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text(title, "TamaPetchi");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_16, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 55);
    statusLabel = lv_label_create(screen);
    lv_obj_align(statusLabel, LV_ALIGN_TOP_MID, 0, 82);
    petShape = lv_obj_create(screen);
    lv_obj_set_size(petShape, 86, 86);
    lv_obj_set_style_radius(petShape, LV_RADIUS_CIRCLE, 0);
    lv_obj_align(petShape, LV_ALIGN_TOP_MID, 0, 112);
    statsLabel = lv_label_create(screen);
    lv_obj_set_style_text_align(statsLabel, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(statsLabel, LV_ALIGN_TOP_MID, 0, 210);
    batteryLabel = lv_label_create(screen);
    lv_obj_align(batteryLabel, LV_ALIGN_TOP_MID, 0, 252);
    controlsLabel = lv_label_create(screen);
    lv_label_set_text(controlsLabel, "BOOT: Feed   POWER: Play");
    lv_obj_align(controlsLabel, LV_ALIGN_TOP_MID, 0, 386);
    button("Feed", -65, 280, Action::Feed);
    button("Play", 65, 280, Action::Play);
    button("Clean", -65, 330, Action::Clean);
    sleepLabel = button("Sleep", 65, 330, Action::Sleep);
    refresh();
}

void updateBattery() {
    if (!batteryLabel) return;
    if (!pmuReady || !power.isBatteryConnect()) {
        lv_label_set_text(batteryLabel, "Battery: unavailable");
        return;
    }
    batteryPercent = static_cast<uint8_t>(power.getBatteryPercent());
    batteryMillivolts = static_cast<uint16_t>(power.getBattVoltage());
    lv_label_set_text_fmt(batteryLabel, "Battery %u%%  %umV%s",
                          batteryPercent, batteryMillivolts,
                          power.isCharging() ? "  Charging" : "");
}

void pollButtons(uint32_t now) {
    const bool reading = digitalRead(0) == LOW;
    if (reading != bootLastReading) {
        bootLastReading = reading;
        bootChangedAt = now;
    }
    if (now - bootChangedAt >= buttonDebounceMs && reading != bootStablePressed) {
        bootStablePressed = reading;
        if (bootStablePressed) performAction(Action::Feed);
    }

    if (pmuReady && now - lastPmuPoll >= 50) {
        lastPmuPoll = now;
        power.getIrqStatus();
        if (power.isPekeyShortPressIrq()) performAction(Action::Play);
        power.clearIrqStatus();
    }
}
}

void setup() {
    Serial.begin(115200);
    pinMode(0, INPUT_PULLUP);
    bootLastReading = digitalRead(0) == LOW;
    bootStablePressed = bootLastReading;
    pet.init();
    storageReady = StorageV2::begin();
    if (!storageReady) {
        Serial.println("[Storage] LittleFS mount failed");
    } else if (StorageV2::exists(PET_DATA_FILE) && !pet.fromJson(StorageV2::read(PET_DATA_FILE))) {
        Serial.println("[Storage] Invalid pet data; starting a new pet");
    }

    if (!panel.begin(40000000)) {
        Serial.println("[Display] CO5300 initialization failed");
        while (true) delay(1000);
    }
    panel.fillScreen(RGB565_BLACK);
    panel.setBrightness(180);
    Wire.begin(15, 14, 400000);
    pmuReady = power.begin(Wire, pmuAddress, 15, 14);
    if (pmuReady) {
        power.enableBattDetection();
        power.enableBattVoltageMeasure();
        power.enableVbusVoltageMeasure();
        power.enableSystemVoltageMeasure();
        power.disableIRQ(XPOWERS_AXP2101_ALL_IRQ);
        power.enableIRQ(XPOWERS_AXP2101_PKEY_SHORT_IRQ);
        power.clearIrqStatus();
        Serial.println("[Power] AXP2101 battery monitor and power-key polling ready");
    } else {
        Serial.println("[Power] AXP2101 not responding; battery and power-key unavailable");
    }
    pinMode(40, OUTPUT);
    digitalWrite(40, LOW);
    delay(10);
    digitalWrite(40, HIGH);
    delay(50);
    pinMode(11, INPUT);
    Wire.beginTransmission(touchAddress);
    if (Wire.endTransmission() != 0) Serial.println("[Touch] CST9217 not responding");
    audioReady = initAudio();
    if (!audioReady) {
        pinMode(46, OUTPUT);
        digitalWrite(46, LOW);
        Serial.println("[Audio] ES8311 speaker feedback unavailable");
    } else {
        Serial.println("[Audio] ES8311 speaker feedback ready");
    }

    lv_init();
    lv_disp_draw_buf_init(&drawBufferDescriptor, drawBuffer, nullptr, screenSize * 20);
    lv_disp_drv_init(&displayDriver);
    displayDriver.hor_res = screenSize;
    displayDriver.ver_res = screenSize;
    displayDriver.draw_buf = &drawBufferDescriptor;
    displayDriver.flush_cb = flush;
    displayDriver.rounder_cb = roundArea;
    lv_disp_drv_register(&displayDriver);
    lv_indev_drv_init(&touchDriver);
    touchDriver.type = LV_INDEV_TYPE_POINTER;
    touchDriver.read_cb = readTouch;
    lv_indev_drv_register(&touchDriver);
    createUi();
    updateBattery();
    lastTelemetry = millis();
    Serial.println("[System] Waveshare AMOLED ready");
}

void loop() {
    static uint32_t lastTick = millis();
    const uint32_t tick = millis();
    lv_tick_inc(tick - lastTick);
    lastTick = tick;
    lv_timer_handler();
    const uint32_t now = millis();
    pollButtons(now);
    if (now - lastTelemetry >= telemetryInterval) {
        updateBattery();
        lastTelemetry = now;
    }
    if (now - lastUpdate >= PET_UPDATE_INTERVAL) {
        pet.update();
        refresh();
        dirty = true;
        lastUpdate = now;
    }
    if (storageReady && dirty && now - lastSave >= saveInterval) {
        if (StorageV2::write(PET_DATA_FILE, pet.toJson())) {
            dirty = false;
        } else {
            Serial.println("[Storage] Failed to save pet data");
        }
        lastSave = now;
    }
    delay(5);
}
