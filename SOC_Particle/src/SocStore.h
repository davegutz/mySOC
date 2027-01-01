//
// MIT License
//
// Copyright (C) 2026 - Dave Gutz
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef PARTICLE
#include "Particle.h"
#endif

// LittleFS paths and autosave defaults (may be overridden in unit configs)
#if !defined(SOC_STORE_FILE_PATH)
#define SOC_STORE_FILE_PATH "/usr/soc_state.bin"
#endif
#if !defined(SOC_STORE_TMP_PATH)
#define SOC_STORE_TMP_PATH "/usr/soc_state.tmp"
#endif
#if !defined(SOC_STORE_SAVE_PERIOD_S)
#define SOC_STORE_SAVE_PERIOD_S 600.0f  // Periodic checkpoint interval, s
#endif
#if !defined(SOC_STORE_MIN_DELTA_PERIOD_S)
#define SOC_STORE_MIN_DELTA_PERIOD_S 60.0f  // Min interval for delta save, s
#endif
#if !defined(SOC_STORE_DELTA_SOC)
#define SOC_STORE_DELTA_SOC 0.005f  // SOC change threshold (0.5%) for save
#endif

// Fixed-size, CRC32-protected binary record persisted to LittleFS flash.
// Decoupled from retained SavedPars so firmware reflashes, linker layout
// shifts, and SavedPars edits never wipe soc, soc_m, soc_ekf, or UNIX time.
struct SocCheckpoint {
  uint32_t magic;        // FILE_MAGIC ("SOCS")
  uint16_t version;      // FILE_VERSION
  uint16_t reserved;     // 0
  uint32_t unix_time;    // UNIX epoch seconds (Time_now_)
  uint32_t crc32;        // CRC32 over record with crc32 field zeroed
  double delta_q;        // Monitor charge change since saturation, C
  double delta_q_model;  // Sim model charge change since saturation, C
  float soc;             // Monitor SOC at save time, frac
  float soc_m;           // Sim model SOC at save time, frac
  float soc_ekf;         // EKF SOC state at save time, frac
  float tb_f;            // Filtered battery temperature at save time, deg C
};

static_assert(sizeof(SocCheckpoint) == 48,
              "SocCheckpoint must remain a packed 48-byte record");

class SocStore {
 public:
  static constexpr uint32_t FILE_MAGIC = 0x534F4353u;  // "SOCS"
  static constexpr uint16_t FILE_VERSION_V1 = 1u;
  static constexpr uint16_t FILE_VERSION = 2u;
  static constexpr uint32_t MIN_VALID_UT = 1700000000UL;  // Nov 2023
  static constexpr uint32_t MAX_VALID_UT = 2100000000UL;

  SocStore();

  // Atomic POSIX LittleFS load/save/erase (load auto-upgrades V1 records)
  bool load(SocCheckpoint* out, const char* path = SOC_STORE_FILE_PATH);
  bool save(double delta_q, double delta_q_model, float soc, float soc_m,
            float soc_ekf, float tb_f, uint32_t unix_time,
            const char* path = SOC_STORE_FILE_PATH,
            const char* tmp_path = SOC_STORE_TMP_PATH);
  bool erase(const char* path = SOC_STORE_FILE_PATH);

  // Update cached live state (called each read frame from loop())
  void update_live(double delta_q, double delta_q_model, float soc, float soc_m,
                   float soc_ekf, float tb_f, uint32_t unix_time,
                   bool allow_save);

  // Rate-limited periodic or delta-triggered autosave
  bool maybe_autosave(double dt_s, bool allow_save,
                      const char* path = SOC_STORE_FILE_PATH,
                      const char* tmp_path = SOC_STORE_TMP_PATH);

  // Flush cached live state to flash (safe to call from System.on reset hook)
  bool flush_live(const char* path = SOC_STORE_FILE_PATH,
                  const char* tmp_path = SOC_STORE_TMP_PATH);

  // One-shot boot restore state so soc_m and soc_ekf survive reset_temp init
  void arm_boot_restore(const SocCheckpoint& rec, bool restore_sim = true,
                        bool restore_ekf = true);
  bool boot_restore_sim_active() const { return boot_restore_sim_; }
  bool boot_restore_ekf_active() const { return boot_restore_ekf_; }
  double boot_restore_delta_q_model() const {
    return boot_restore_delta_q_model_;
  }
  float boot_restore_soc_ekf() const { return boot_restore_soc_ekf_; }
  void clear_boot_restore_sim() { boot_restore_sim_ = false; }
  void clear_boot_restore_ekf() { boot_restore_ekf_ = false; }
  void clear_boot_restore() {
    boot_restore_sim_ = false;
    boot_restore_ekf_ = false;
  }

  static bool is_valid_ut(uint32_t ut) {
    return ut >= MIN_VALID_UT && ut <= MAX_VALID_UT;
  }
  static bool is_valid_record(const SocCheckpoint& rec);

  bool live_valid() const { return live_valid_; }

 private:
  struct SocCheckpointV1 {
    uint32_t magic;
    uint16_t version;
    uint16_t reserved;
    uint32_t unix_time;
    uint32_t crc32;
    double delta_q;
    float soc;
    float tb_f;
  };
  static_assert(sizeof(SocCheckpointV1) == 32,
                "SocCheckpointV1 must remain 32 bytes for V1 upgrade");

  static uint32_t crc32_compute(const void* data, size_t len);
  static uint32_t compute_record_crc(SocCheckpoint rec);
  static uint32_t compute_v1_crc(SocCheckpointV1 rec);
  static bool is_valid_values(double delta_q, double delta_q_model, float soc,
                              float soc_m, float soc_ekf, float tb_f);
  static void ensure_parent_dir(const char* path);
  bool write_record_unlocked(const SocCheckpoint& rec, const char* path,
                             const char* tmp_path);

#ifdef PARTICLE
  RecursiveMutex mutex_;
#endif
  SocCheckpoint live_;
  bool live_valid_;
  bool has_saved_;
  float last_saved_soc_;
  float last_saved_soc_m_;
  float last_saved_soc_ekf_;
  float since_save_s_;
  bool boot_restore_sim_;
  bool boot_restore_ekf_;
  double boot_restore_delta_q_model_;
  float boot_restore_soc_ekf_;
};

extern SocStore soc_store;

#ifdef PARTICLE
// Register System.on(reset | firmware_update) hook to flush SOC before reboot
void soc_store_register_reset_hook();
#endif
