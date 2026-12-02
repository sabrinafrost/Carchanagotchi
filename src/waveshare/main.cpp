#include <Arduino.h>
#include <Arduino_GFX_Library.h>
#include <Wire.h>
#include <lvgl.h>

#include "Pet_v2.h"
#include "Storage_v2.h"

namespace {
constexpr int screenSize = 466;
constexpr uint8_t touchAddress = 0x5a;
constexpr uint32_t saveInterval = 30000;

Arduino_ESP32QSPI bus(12, 38, 4, 5, 6, 7);
Arduino_CO5300 panel(&bus, 39, 0, screenSize, screenSize, 6, 0, 0, 0);
lv_color_t drawBuffer[screenSize * 20];
lv_disp_draw_buf_t drawBufferDescriptor;
lv_disp_drv_t displayDriver;
lv_indev_drv_t touchDriver;
PetEngine pet;
lv_obj_t *statusLabel;
lv_obj_t *statsLabel;
lv_obj_t *petShape;
lv_obj_t *sleepLabel;
bool storageReady = false;
bool dirty = false;
uint32_t lastUpdate = 0;
uint32_t lastSave = 0;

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
void act(lv_event_t *event) {
    const auto action = static_cast<Action>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)));
    switch (action) {
        case Action::Feed: pet.feed(); break;
        case Action::Play: pet.play(); break;
        case Action::Clean: pet.clean(); break;
        case Action::Sleep: pet.isSleeping() ? pet.wake() : pet.sleep(); break;
    }
    dirty = true;
    refresh();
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
    button("Feed", -65, 280, Action::Feed);
    button("Play", 65, 280, Action::Play);
    button("Clean", -65, 330, Action::Clean);
    sleepLabel = button("Sleep", 65, 330, Action::Sleep);
    refresh();
}
}

void setup() {
    Serial.begin(115200);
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
    pinMode(40, OUTPUT);
    digitalWrite(40, LOW);
    delay(10);
    digitalWrite(40, HIGH);
    delay(50);
    pinMode(11, INPUT);
    Wire.beginTransmission(touchAddress);
    if (Wire.endTransmission() != 0) Serial.println("[Touch] CST9217 not responding");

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
    Serial.println("[System] Waveshare AMOLED ready");
}

void loop() {
    static uint32_t lastTick = millis();
    const uint32_t tick = millis();
    lv_tick_inc(tick - lastTick);
    lastTick = tick;
    lv_timer_handler();
    const uint32_t now = millis();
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
