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

#include <stdint.h>

#include "myLibrary/myTables.h"

// Configurable defaults (may be overridden in unit config headers)
#if !defined(VOC_LEARN_MODE)
#define VOC_LEARN_MODE 1  // 0=off, 1=shadow-observe, 2=active, 3=frozen-active
#endif
#if !defined(VOC_LEARN_IB_MAX)
#define VOC_LEARN_IB_MAX 2.0f  // Quiet current gate per 12V unit, A (2.0)
#endif
#if !defined(VOC_LEARN_SETTLE_S)
#define VOC_LEARN_SETTLE_S 120.0f  // Quiet dwell time before learning, s (120)
#endif
#if !defined(VOC_LEARN_PRIOR_W)
#define VOC_LEARN_PRIOR_W 4.0f  // Prior pseudo-count W0, eff-min (4.0)
#endif
#if !defined(VOC_LEARN_MAX_W)
#define VOC_LEARN_MAX_W 200.0f  // Steady-state cap Wmax, eff-min (200.0)
#endif
#if !defined(VOC_LEARN_TAU_EFF_S)
#define VOC_LEARN_TAU_EFF_S 60.0f  // Seconds per 1 effective sample, s (60.0)
#endif
#if !defined(VOC_LEARN_MAX_STEP_ERR)
#define VOC_LEARN_MAX_STEP_ERR 0.50  // Huber clip on single-step residual, V
#endif
#if !defined(VOC_LEARN_MAX_DELTA_V)
#define VOC_LEARN_MAX_DELTA_V 2.50  // Max deviation from prior node, V
#endif
#if !defined(VOC_LEARN_MIN_SLOPE)
#define VOC_LEARN_MIN_SLOPE 0.005  // Minimum active dV/dSOC slope, V/frac
#endif
#if !defined(VOC_LEARN_FLOOR_V)
#define VOC_LEARN_FLOOR_V 4.05  // BMS-off floor threshold in prior table, V
#endif
#if !defined(VOC_LEARN_V_MIN)
#define VOC_LEARN_V_MIN 2.0  // Absolute lower voltage bound, V
#endif
#if !defined(VOC_LEARN_V_MAX)
#define VOC_LEARN_V_MAX 17.0  // Absolute upper voltage bound, V
#endif
#if !defined(VOC_LEARN_SAVE_PERIOD_S)
#define VOC_LEARN_SAVE_PERIOD_S 1800.0f  // Auto-save interval to LittleFS, s
#endif
#if !defined(VOC_LEARN_FILE_PATH)
#define VOC_LEARN_FILE_PATH "/usr/voc_learn.bin"
#endif
#if !defined(VOC_LEARN_TMP_PATH)
#define VOC_LEARN_TMP_PATH "/usr/voc_learn.tmp"
#endif

// Operating modes for adaptive VOC(soc, Tb) learning
enum VocLearnMode : uint8_t {
  VOC_LEARN_OFF = 0,     // Disabled; lookup uses fixed prior table
  VOC_LEARN_SHADOW = 1,  // Learns in background; lookup still uses prior table
  VOC_LEARN_ACTIVE = 2,  // Learns AND replaces assign_voc_soc() lookup on Mon
  VOC_LEARN_FROZEN = 3   // Learning paused; lookup uses learned table on Mon
};

// Adaptive 2-D VOC(soc, Tb) table:
//   - Inherits from TableInterp2D so it plugs directly into Chemistry::voc_T_.
//   - Base v_[] preserves the immutable chemistry prior from assign_voc_soc().
//   - v_learned_[] is updated online from quiet (soc, Tb_f, voc_stat_f)
//     observations via normalized bilinear RLS/LMS with Weighted PAVA
//     monotonicity enforcement along the SOC axis.
//   - Persists atomically to LittleFS flash with CRC32 validation.
class AdaptiveVocTable : public TableInterp2D {
 public:
  static constexpr uint16_t MAX_SOC_NODES = 32;
  static constexpr uint32_t FILE_MAGIC = 0x564F434Cu;  // "VOCL"
  static constexpr uint16_t FILE_VERSION_V1 = 1u;
  static constexpr uint16_t FILE_VERSION = 2u;

  AdaptiveVocTable(const uint16_t n, const uint16_t m, const double* x,
                   const double* y, const double* v_prior,
                   const uint8_t mod_code, const double dx = 0.0,
                   const double dy = 0.0, const double dz = 0.0);
  ~AdaptiveVocTable() override;

  // TableInterp2D overrides
  double interp(double x, double y) override;
  void pretty_print() override;

  // Explicit access to prior vs learned surfaces (includes dz_)
  double interp_learned(double x, double y) const;
  double interp_prior(double x, double y) const;
  float interp_var(double x, double y) const;
  float interp_std(double x, double y) const;

  // Online observation update:
  //   soc     : trusted Coulomb-counted SOC (fraction)
  //   tb_f    : filtered battery temperature (deg C)
  //   voc_obs : filtered voc_stat_f minus chem_.dvoc (V)
  //   dt_s    : elapsed sample time (s)
  // Returns true if the observation was accepted and updated the table.
  bool observe(double soc, double tb_f, double voc_obs, double dt_s);

  // Enforce dV/dSOC >= min_slope_ on active region of temperature row j
  // using Weighted Pool Adjacent Violators Algorithm (PAVA).
  void enforce_monotonicity(uint16_t j);

  // Reset learned table back to seeded prior
  void reset_to_prior();

  // LittleFS / POSIX binary persistence (atomic write via temp + rename)
  bool save(const char* path = VOC_LEARN_FILE_PATH,
            const char* tmp_path = VOC_LEARN_TMP_PATH);
  bool load(const char* path = VOC_LEARN_FILE_PATH);
  bool erase_file(const char* path = VOC_LEARN_FILE_PATH);
  bool maybe_autosave(double dt_s, bool allow_save,
                      const char* path = VOC_LEARN_FILE_PATH,
                      const char* tmp_path = VOC_LEARN_TMP_PATH);

  // Accessors & configuration
  uint8_t mode() const { return mode_; }
  void set_mode(uint8_t m);
  void init_mode(uint8_t m) {
    mode_ = (m <= VOC_LEARN_FROZEN) ? m : static_cast<uint8_t>(VOC_LEARN_SHADOW);
  }
  const char* mode_str() const;
  bool is_active_lookup() const {
    return mode_ == VOC_LEARN_ACTIVE || mode_ == VOC_LEARN_FROZEN;
  }
  bool is_observing() const {
    return mode_ == VOC_LEARN_SHADOW || mode_ == VOC_LEARN_ACTIVE;
  }
  void set_prior_weight(float w0);
  float prior_weight() const { return prior_weight_; }
  bool dirty() const { return dirty_; }
  bool loaded_from_flash() const { return loaded_from_flash_; }
  uint32_t obs_count() const { return obs_count_; }
  float obs_time_s() const { return obs_time_s_; }
  float last_err() const { return last_err_; }
  float rms_err() const;
  uint16_t visited_nodes() const;
  double v_learned(uint16_t i, uint16_t j) const {
    if (v_learned_ == nullptr || i >= n1_ || j >= n2_) return 0.0;
    return v_learned_[(size_t)j * n1_ + i];
  }
  double v_prior(uint16_t i, uint16_t j) const {
    if (v_ == nullptr || i >= n1_ || j >= n2_) return 0.0;
    return v_[(size_t)j * n1_ + i];
  }
  float n_eff(uint16_t i, uint16_t j) const {
    if (n_eff_ == nullptr || i >= n1_ || j >= n2_) return 0.0f;
    return n_eff_[(size_t)j * n1_ + i];
  }
  float v_var(uint16_t i, uint16_t j) const {
    if (v_var_ == nullptr || i >= n1_ || j >= n2_) return 0.0f;
    return v_var_[(size_t)j * n1_ + i];
  }
  float v_std(uint16_t i, uint16_t j) const;

  // Detailed diagnostic printout for Talk 'PL'
  void pretty_print_status(bool cc_anchored, float quiet_time_s, double soc,
                           double tb_f, double voc_stat_f, double dvoc,
                           bool vb_disabled = false) const;
  void print_c_table() const;

 private:
  struct FileHeader {
    uint32_t magic;
    uint16_t version;
    uint8_t mod_code;
    uint8_t mode;
    uint16_t n_s;
    uint16_t m_t;
    uint32_t obs_count;
    float obs_time_s;
    uint32_t grid_crc;
    uint32_t data_crc;
  };

  static uint32_t crc32_update(uint32_t crc, const void* data, size_t len);
  uint32_t compute_grid_crc() const;
  uint32_t compute_data_crc(const float* v_buf, const float* n_buf,
                            const float* var_buf = nullptr) const;
  void ensure_parent_dir(const char* path) const;

  uint8_t mod_code_;
  uint8_t mode_;
  double* v_learned_;
  float* n_eff_;
  float* v_var_;
  float prior_weight_;
  float max_weight_;
  float tau_eff_s_;
  double max_step_err_;
  double max_delta_v_;
  double min_slope_;
  float save_period_s_;
  float since_save_s_;
  uint32_t obs_count_;
  float obs_time_s_;
  float last_err_;
  float ema_err2_;
  bool dirty_;
  bool loaded_from_flash_;
};
