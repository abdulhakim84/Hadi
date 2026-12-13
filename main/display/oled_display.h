#ifndef OLED_DISPLAY_H
#define OLED_DISPLAY_H

#include "lvgl_display.h"

#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <stdint.h>

enum class FaceState {
    Idle,
    Listening,
    Speaking
};

enum class Emotion {
    Neutral,
    Happy,
    Sad,
    Angry,
    Sleepy,
    Funny
};

class OledDisplay : public LvglDisplay {
private:
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;

    // Elemen UI Animasi Wajah
    lv_obj_t* container_ = nullptr;
    lv_obj_t* left_eye_ = nullptr;
    lv_obj_t* right_eye_ = nullptr;
    lv_obj_t* mouth_ = nullptr;
    lv_obj_t* left_brow_ = nullptr;   // alis (marah/sedih)
    lv_obj_t* right_brow_ = nullptr;
    lv_obj_t* mouth_arc_ = nullptr;   // mulut busur (senyum/cemberut)
    lv_obj_t* clock_label_ = nullptr; // teks jam
    lv_obj_t* desk_canvas_ = nullptr;  // layar meja: kanvas (jam/tanggal/cuaca digambar sendiri)
    lv_draw_buf_t* desk_buf_ = nullptr;
    lv_timer_t* timer_ = nullptr;

    // Variabel Status dan Parameter Animasi
    FaceState state_ = FaceState::Idle;
    Emotion emotion_ = Emotion::Neutral;
    bool emotion_locked_ = false;  // true jika emosi diatur manual lewat MCP

    // Mode jam
    bool clock_active_ = false;
    uint32_t clock_until_ = 0;     // waktu (tick LVGL) jam berhenti ditampilkan
    int clock_minute_ = -2;        // menit terakhir yang ditampilkan
    bool text_mode_ = false;       // true jika label dipakai menampilkan teks (bukan jam)

    // Layar meja (jam/tanggal/cuaca saat standby)
    bool desk_requested_ = false;  // diminta Application (true saat Idle)
    bool desk_enabled_ = true;     // false = wajah selalu tampil (diatur dari web)
    bool desk_visible_ = false;
    uint32_t desk_show_at_ = 0;
    int64_t desk_key_ = -2;         // detik terakhir yang digambar
    uint32_t desk_weather_ver_ = 0xFFFFFFFF;
    int desk_page_ = 0;
    uint32_t desk_page_at_ = 0;
    void UpdateDesk();
    void ShowDesk();
    void HideDesk();
    void RedrawDesk();
    int DeskDrawText(int x, int y, const char* text, int scale, int gap, int scale_y = 0);
    int DeskTextWidth(const char* text, int scale, int gap);
    void HideDeskLabelsForOverlay();
    int eye_size_ = 16;
    int idle_move_offset_x_ = 0;
    int idle_move_offset_y_ = 0;
    int blink_phase_ = 0;
    uint32_t speak_last_update_ = 0;
    int speak_mouth_target_ = 0;

    // Variabel tambahan untuk pergerakan mata saat berbicara (Speaking)
    int speak_move_offset_x_ = 0;
    int speak_move_offset_y_ = 0;
    uint32_t speak_eye_last_update_ = 0;

    // Fungsi Internal Animasi Wajah
    void IdleBehavior(int base_eye_height);
    void ListeningBehavior(int base_eye_height);
    void SpeakingBehavior(int eye_height);
    void ApplyEmotion(int eye_height);
    void UpdateClock();
    void Update();

    virtual bool Lock(int timeout_ms = 0) override;
    virtual void Unlock() override;

public:
    OledDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width, int height, bool mirror_x, bool mirror_y);
    ~OledDisplay();

    virtual void SetupUI() override;
    virtual void SetChatMessage(const char* role, const char* content) override;
    virtual void SetEmotion(const char* emotion) override;
    virtual void SetTheme(Theme* theme) override;

    void SetState(FaceState state);
    // Atur ekspresi wajah dari luar (tool MCP). Return false jika nama tidak dikenal.
    bool SetFaceMode(const char* mode);
    // Nama ekspresi yang sedang dikunci ("auto" jika mengikuti percakapan).
    const char* FaceModeName() const;
    // Layar standby: true = jam/tanggal, false = selalu tampilkan wajah.
    void SetDeskEnabled(bool on);
    bool IsDeskEnabled() const { return desk_enabled_; }
    // Tampilkan jam selama beberapa detik, lalu kembali ke wajah.
    void ShowClock(int seconds);
    // Tampilkan teks di tengah layar (menggantikan wajah) sampai HideText() dipanggil.
    void ShowText(const char* text);
    // Layar meja: true saat standby (jam+tanggal+cuaca), false saat wajah dibutuhkan.
    void SetDeskScreen(bool on);
    void HideText();
};

#endif // OLED_DISPLAY_H
