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

#include "AdaptiveVocTable.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef PARTICLE
#include "Particle.h"
#include "serial.h"
#define VOC_PRINTF(...) Serial.printf(__VA_ARGS__)
#else
#define VOC_PRINTF(...) printf(__VA_ARGS__)
#endif

namespace {

inline double clamp_d(double v, double lo, double hi) {
  if (!isfinite(v)) return lo;
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

bool write_all(int fd, const void* buf, size_t len) {
  const uint8_t* p = static_cast<const uint8_t*>(buf);
  size_t remaining = len;
  while (remaining > 0) {
    ssize_t n = write(fd, p, remaining);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      return false;
    }
    p += n;
    remaining -= static_cast<size_t>(n);
  }
  return true;
}

bool read_all(int fd, void* buf, size_t len) {
  uint8_t* p = static_cast<uint8_t*>(buf);
  size_t remaining = len;
  while (remaining > 0) {
    ssize_t n = read(fd, p, remaining);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      return false;
    }
    p += n;
    remaining -= static_cast<size_t>(n);
  }
  return true;
}

}  // namespace

AdaptiveVocTable::AdaptiveVocTable(const uint16_t n, const uint16_t m,
                                   const double* x, const double* y,
                                   const double* v_prior,
                                   const uint8_t mod_code, const double dx,
                                   const double dy, const double dz)
    : TableInterp2D(n, m, const_cast<double*>(x), const_cast<double*>(y),
                    const_cast<double*>(v_prior)),
      mod_code_(mod_code),
      mode_(VOC_LEARN_MODE),
      v_learned_(nullptr),
      n_eff_(nullptr),
      v_var_(nullptr),
      prior_weight_(VOC_LEARN_PRIOR_W),
      max_weight_(VOC_LEARN_MAX_W),
      tau_eff_s_(VOC_LEARN_TAU_EFF_S),
      max_step_err_(VOC_LEARN_MAX_STEP_ERR),
      max_delta_v_(VOC_LEARN_MAX_DELTA_V),
      min_slope_(VOC_LEARN_MIN_SLOPE),
      save_period_s_(VOC_LEARN_SAVE_PERIOD_S),
      since_save_s_(0.0f),
      obs_count_(0u),
      obs_time_s_(0.0f),
      last_err_(0.0f),
      ema_err2_(0.0f),
      dirty_(false),
      loaded_from_flash_(false) {
  dx_ = dx;
  dy_ = dy;
  dz_ = dz;
  const size_t total = static_cast<size_t>(n1_) * static_cast<size_t>(n2_);
  v_learned_ = new double[total];
  n_eff_ = new float[total];
  v_var_ = new float[total];
  reset_to_prior();
}

AdaptiveVocTable::~AdaptiveVocTable() {
  delete[] v_learned_;
  delete[] n_eff_;
  delete[] v_var_;
}

double AdaptiveVocTable::interp(double x, double y) {
  if (is_active_lookup()) {
    return interp_learned(x, y);
  }
  return interp_prior(x, y);
}

double AdaptiveVocTable::interp_learned(double x, double y) const {
  return tab2(x + dx_, y + dy_, x_, y_, v_learned_, n1_, n2_) + dz_;
}

double AdaptiveVocTable::interp_prior(double x, double y) const {
  return tab2(x + dx_, y + dy_, x_, y_, v_, n1_, n2_) + dz_;
}

float AdaptiveVocTable::interp_var(double x, double y) const {
  if (v_var_ == nullptr || n1_ < 1 || n2_ < 1) return 0.0f;
  const double x_in = x + dx_;
  const double y_in = y + dy_;
  if (!isfinite(x_in) || !isfinite(y_in)) return 0.0f;
  int high1 = 0, low1 = 0, high2 = 0, low2 = 0;
  double dx1 = 0.0, dx2 = 0.0;
  binsearch(x_in, x_, n1_, &high1, &low1, &dx1);
  binsearch(y_in, y_, n2_, &high2, &low2, &dx2);
  const double v00 = static_cast<double>(v_var_[low2 * n1_ + low1]);
  const double v10 = static_cast<double>(v_var_[low2 * n1_ + high1]);
  const double v01 = static_cast<double>(v_var_[high2 * n1_ + low1]);
  const double v11 = static_cast<double>(v_var_[high2 * n1_ + high1]);
  const double r0 = v00 + dx1 * (v10 - v00);
  const double r1 = v01 + dx1 * (v11 - v01);
  const double out = r0 + dx2 * (r1 - r0);
  return (isfinite(out) && out > 0.0) ? static_cast<float>(out) : 0.0f;
}

float AdaptiveVocTable::interp_std(double x, double y) const {
  const float var = interp_var(x, y);
  return (var > 0.0f) ? sqrtf(var) : 0.0f;
}

float AdaptiveVocTable::v_std(uint16_t i, uint16_t j) const {
  const float var = v_var(i, j);
  return (var > 0.0f) ? sqrtf(var) : 0.0f;
}

void AdaptiveVocTable::set_mode(uint8_t m) {
  if (m > VOC_LEARN_FROZEN) m = VOC_LEARN_SHADOW;
  if (mode_ != m) {
    mode_ = m;
    dirty_ = true;
  }
}

const char* AdaptiveVocTable::mode_str() const {
  switch (mode_) {
    case VOC_LEARN_OFF:
      return "OFF";
    case VOC_LEARN_SHADOW:
      return "SHADOW";
    case VOC_LEARN_ACTIVE:
      return "ACTIVE";
    case VOC_LEARN_FROZEN:
      return "FROZEN";
    default:
      return "UNKNOWN";
  }
}

void AdaptiveVocTable::set_prior_weight(float w0) {
  if (isfinite(w0) && w0 >= 0.5f && w0 <= 100.0f) {
    prior_weight_ = w0;
  }
}

float AdaptiveVocTable::rms_err() const {
  return (obs_count_ > 0u && ema_err2_ > 0.0f) ? sqrtf(ema_err2_) : 0.0f;
}

uint16_t AdaptiveVocTable::visited_nodes() const {
  uint16_t cnt = 0;
  const size_t total = static_cast<size_t>(n1_) * static_cast<size_t>(n2_);
  for (size_t k = 0; k < total; k++) {
    if (n_eff_[k] > 0.01f) cnt++;
  }
  return cnt;
}

void AdaptiveVocTable::reset_to_prior() {
  const size_t total = static_cast<size_t>(n1_) * static_cast<size_t>(n2_);
  for (size_t k = 0; k < total; k++) {
    v_learned_[k] = v_[k];
    n_eff_[k] = 0.0f;
    v_var_[k] = 0.0f;
  }
  obs_count_ = 0u;
  obs_time_s_ = 0.0f;
  last_err_ = 0.0f;
  ema_err2_ = 0.0f;
  since_save_s_ = 0.0f;
  dirty_ = false;
  loaded_from_flash_ = false;
}

bool AdaptiveVocTable::observe(double soc, double tb_f, double voc_obs,
                               double dt_s) {
  if (!is_observing()) return false;
  if (n1_ < 2 || n2_ < 1) return false;
  if (!isfinite(soc) || !isfinite(tb_f) || !isfinite(voc_obs) ||
      !isfinite(dt_s) || dt_s <= 0.0) {
    return false;
  }
  const double x_in = soc + dx_;
  const double y_in = tb_f + dy_;
  if (!isfinite(x_in) || !isfinite(y_in)) return false;
  if (x_in < x_[0] - 0.05 || x_in > x_[n1_ - 1] + 0.05) return false;
  if (voc_obs < VOC_LEARN_V_MIN || voc_obs > VOC_LEARN_V_MAX) return false;

  // Locate bilinear cell
  int high1 = 0, low1 = 0, high2 = 0, low2 = 0;
  double dx1 = 0.0, dx2 = 0.0;
  binsearch(x_in, x_, n1_, &high1, &low1, &dx1);
  binsearch(y_in, y_, n2_, &high2, &low2, &dx2);

  // Merge duplicate corner indices (occurs on boundary clamping)
  const int raw_idx[4] = {
      low2 * n1_ + low1,
      low2 * n1_ + high1,
      high2 * n1_ + low1,
      high2 * n1_ + high1,
  };
  const double raw_w[4] = {
      (1.0 - dx1) * (1.0 - dx2),
      dx1 * (1.0 - dx2),
      (1.0 - dx1) * dx2,
      dx1 * dx2,
  };

  int uidx[4];
  double uw[4];
  int nu = 0;
  for (int c = 0; c < 4; c++) {
    if (raw_w[c] <= 1e-9) continue;
    bool merged = false;
    for (int u = 0; u < nu; u++) {
      if (uidx[u] == raw_idx[c]) {
        uw[u] += raw_w[c];
        merged = true;
        break;
      }
    }
    if (!merged) {
      uidx[nu] = raw_idx[c];
      uw[nu] = raw_w[c];
      nu++;
    }
  }
  if (nu == 0) return false;

  double sw = 0.0;
  for (int u = 0; u < nu; u++) sw += uw[u] * uw[u];
  if (!isfinite(sw) || sw <= 1e-9) return false;

  // Prediction residual (Huber-clipped to reject glitches)
  const double v_hat = interp_learned(soc, tb_f);
  if (!isfinite(v_hat)) return false;
  const double e_raw = voc_obs - v_hat;
  const double e = clamp_d(e_raw, -max_step_err_, max_step_err_);

  // Frame-rate invariant effective observation weight
  const double omega = clamp_d(dt_s / static_cast<double>(tau_eff_s_), 0.0, 1.0);
  if (omega <= 0.0) return false;

  // Normalized bilinear diagonal-RLS update:
  //   sum_u w_u * gain_u = sum_u (w_u^2 / sw) * (omega / (W0 + n_eff_u + omega))
  //   which is a strict convex combination in (0, 1), guaranteeing non-oscillatory
  //   convergence both on grid nodes and in bilinear cell interiors.
  // Per-node accumulated variance uses the Huber-clipped residual e with the
  // same effective weight dw and aging cap Wmax (exact weighted average during
  // ramp-up, transitioning to EWMA with memory Wmax at steady state).
  const double e2 = e * e;
  for (int u = 0; u < nu; u++) {
    const int k = uidx[u];
    const double w = uw[u];
    const double dw = omega * w;
    const double denom = static_cast<double>(prior_weight_) +
                         static_cast<double>(n_eff_[k]) + omega;
    const double gain = (w / sw) * (omega / denom);
    const double v_new = v_learned_[k] + gain * e;
    const double v_lo = fmax(VOC_LEARN_V_MIN, v_[k] - max_delta_v_);
    const double v_hi = fmin(VOC_LEARN_V_MAX, v_[k] + max_delta_v_);
    v_learned_[k] = clamp_d(v_new, v_lo, v_hi);
    const double n_next_d = static_cast<double>(n_eff_[k]) + dw;
    const double n_capped = (n_next_d < static_cast<double>(max_weight_))
                                ? n_next_d
                                : static_cast<double>(max_weight_);
    if (n_capped > 0.0) {
      const double alpha_v = clamp_d(dw / n_capped, 0.0, 1.0);
      v_var_[k] = static_cast<float>(
          (1.0 - alpha_v) * static_cast<double>(v_var_[k]) + alpha_v * e2);
    }
    n_eff_[k] = static_cast<float>(n_capped);
  }

  // Enforce strict monotonicity along SOC for affected temperature row(s)
  enforce_monotonicity(static_cast<uint16_t>(low2));
  if (high2 != low2) {
    enforce_monotonicity(static_cast<uint16_t>(high2));
  }

  // Diagnostics
  last_err_ = static_cast<float>(e_raw);
  const float alpha_ema = static_cast<float>(clamp_d(dt_s / 300.0, 0.005, 0.25));
  if (obs_count_ == 0u) {
    ema_err2_ = static_cast<float>(e_raw * e_raw);
  } else {
    ema_err2_ = (1.0f - alpha_ema) * ema_err2_ +
                alpha_ema * static_cast<float>(e_raw * e_raw);
  }
  obs_count_++;
  obs_time_s_ += static_cast<float>(dt_s);
  dirty_ = true;
  return true;
}

void AdaptiveVocTable::enforce_monotonicity(uint16_t j) {
  if (j >= n2_ || n1_ < 2 || n1_ > MAX_SOC_NODES) return;
  const uint16_t row = j * n1_;

  // Identify first active SOC breakpoint above the BMS-off floor
  uint16_t i_start = 0;
  while (i_start < n1_ && v_[row + i_start] <= VOC_LEARN_FLOOR_V) {
    i_start++;
  }
  if (i_start >= n1_ - 1) return;

  const uint16_t m = n1_ - i_start;

  // Stack-based Weighted Pool Adjacent Violators Algorithm (PAVA)
  // on shifted values z[k] = v[i_start + k] - min_slope_ * x[i_start + k]
  uint16_t blk_start[MAX_SOC_NODES];
  uint16_t blk_end[MAX_SOC_NODES];
  double blk_wsum[MAX_SOC_NODES];
  double blk_wzsum[MAX_SOC_NODES];
  double blk_val[MAX_SOC_NODES];
  int top = -1;

  for (uint16_t k = 0; k < m; k++) {
    const uint16_t idx = row + i_start + k;
    // Light floor weight (0.25) so observed nodes dominate unvisited priors
    // during isotonic projection while remaining well-conditioned at n_eff=0.
    const double wt = 0.25 + static_cast<double>(n_eff_[idx]);
    const double z = v_learned_[idx] - min_slope_ * x_[i_start + k];

    top++;
    blk_start[top] = k;
    blk_end[top] = k;
    blk_wsum[top] = wt;
    blk_wzsum[top] = wt * z;
    blk_val[top] = z;

    while (top > 0 && blk_val[top - 1] > blk_val[top]) {
      blk_end[top - 1] = blk_end[top];
      blk_wsum[top - 1] += blk_wsum[top];
      blk_wzsum[top - 1] += blk_wzsum[top];
      blk_val[top - 1] = blk_wzsum[top - 1] / blk_wsum[top - 1];
      top--;
    }
  }

  const double floor_v = (i_start > 0) ? v_learned_[row + i_start - 1]
                                       : VOC_LEARN_V_MIN;
  for (int b = 0; b <= top; b++) {
    for (uint16_t k = blk_start[b]; k <= blk_end[b]; k++) {
      const uint16_t idx = row + i_start + k;
      const double v_out = blk_val[b] + min_slope_ * x_[i_start + k];
      v_learned_[idx] = clamp_d(v_out, floor_v, VOC_LEARN_V_MAX);
    }
  }
}

uint32_t AdaptiveVocTable::crc32_update(uint32_t crc, const void* data,
                                        size_t len) {
  const uint8_t* bytes = static_cast<const uint8_t*>(data);
  crc = ~crc;
  for (size_t i = 0; i < len; i++) {
    crc ^= bytes[i];
    for (int bit = 0; bit < 8; bit++) {
      const uint32_t mask = -(crc & 1u);
      crc = (crc >> 1) ^ (0xEDB88320u & mask);
    }
  }
  return ~crc;
}

uint32_t AdaptiveVocTable::compute_grid_crc() const {
  uint32_t crc = 0u;
  for (uint16_t i = 0; i < n1_; i++) {
    const float xf = static_cast<float>(x_[i]);
    crc = crc32_update(crc, &xf, sizeof(xf));
  }
  for (uint16_t j = 0; j < n2_; j++) {
    const float yf = static_cast<float>(y_[j]);
    crc = crc32_update(crc, &yf, sizeof(yf));
  }
  return crc;
}

uint32_t AdaptiveVocTable::compute_data_crc(const float* v_buf,
                                            const float* n_buf,
                                            const float* var_buf) const {
  const size_t total = static_cast<size_t>(n1_) * static_cast<size_t>(n2_);
  uint32_t crc = 0u;
  crc = crc32_update(crc, v_buf, total * sizeof(float));
  crc = crc32_update(crc, n_buf, total * sizeof(float));
  if (var_buf != nullptr) {
    crc = crc32_update(crc, var_buf, total * sizeof(float));
  }
  return crc;
}

void AdaptiveVocTable::ensure_parent_dir(const char* path) const {
  if (path == nullptr) return;
  const char* slash = strrchr(path, '/');
  if (!slash || slash == path) return;
  char dir[64];
  const size_t dlen = static_cast<size_t>(slash - path);
  if (dlen >= sizeof(dir)) return;
  memcpy(dir, path, dlen);
  dir[dlen] = '\0';
  mkdir(dir, 0775);  // Ignore EEXIST
}

bool AdaptiveVocTable::save(const char* path, const char* tmp_path) {
  if (path == nullptr || tmp_path == nullptr) return false;
  const size_t total = static_cast<size_t>(n1_) * static_cast<size_t>(n2_);
  if (total == 0) return false;

  float* v_buf = new float[total];
  if (v_buf == nullptr) return false;
  for (size_t k = 0; k < total; k++) {
    v_buf[k] = static_cast<float>(v_learned_[k]);
  }

  FileHeader hdr;
  hdr.magic = FILE_MAGIC;
  hdr.version = FILE_VERSION;
  hdr.mod_code = mod_code_;
  hdr.mode = mode_;
  hdr.n_s = n1_;
  hdr.m_t = n2_;
  hdr.obs_count = obs_count_;
  hdr.obs_time_s = obs_time_s_;
  hdr.grid_crc = compute_grid_crc();
  hdr.data_crc = compute_data_crc(v_buf, n_eff_, v_var_);

  ensure_parent_dir(tmp_path);
  int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0664);
  if (fd < 0) {
    delete[] v_buf;
    VOC_PRINTF("AdaptiveVocTable::save open(%s) failed errno=%d\n", tmp_path,
               errno);
    return false;
  }

  const bool ok = write_all(fd, &hdr, sizeof(hdr)) &&
                  write_all(fd, v_buf, total * sizeof(float)) &&
                  write_all(fd, n_eff_, total * sizeof(float)) &&
                  write_all(fd, v_var_, total * sizeof(float));
  const int close_rc = close(fd);
  delete[] v_buf;

  if (!ok || close_rc != 0) {
    unlink(tmp_path);
    VOC_PRINTF("AdaptiveVocTable::save write failed errno=%d\n", errno);
    return false;
  }

  if (rename(tmp_path, path) != 0) {
    unlink(tmp_path);
    VOC_PRINTF("AdaptiveVocTable::save rename failed errno=%d\n", errno);
    return false;
  }

  dirty_ = false;
  since_save_s_ = 0.0f;
  loaded_from_flash_ = true;
  return true;
}

bool AdaptiveVocTable::load(const char* path) {
  const size_t total = static_cast<size_t>(n1_) * static_cast<size_t>(n2_);
  if (total == 0) return false;

  if (path == nullptr) return false;
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    return false;  // Not yet saved (expected on first boot)
  }

  FileHeader hdr;
  if (!read_all(fd, &hdr, sizeof(hdr))) {
    close(fd);
    return false;
  }

  const bool has_var = (hdr.version == FILE_VERSION);
  if (hdr.magic != FILE_MAGIC ||
      (hdr.version != FILE_VERSION && hdr.version != FILE_VERSION_V1) ||
      hdr.mod_code != mod_code_ || hdr.n_s != n1_ || hdr.m_t != n2_ ||
      hdr.grid_crc != compute_grid_crc() || hdr.mode > VOC_LEARN_FROZEN ||
      !isfinite(hdr.obs_time_s) || hdr.obs_time_s < 0.0f) {
    close(fd);
    VOC_PRINTF(
        "AdaptiveVocTable::load mismatch/invalid header (keeping prior)\n");
    return false;
  }

  float* v_buf = new float[total];
  float* n_buf = new float[total];
  float* var_buf = has_var ? new float[total] : nullptr;
  if (v_buf == nullptr || n_buf == nullptr || (has_var && var_buf == nullptr)) {
    delete[] v_buf;
    delete[] n_buf;
    delete[] var_buf;
    close(fd);
    return false;
  }
  const bool ok = read_all(fd, v_buf, total * sizeof(float)) &&
                  read_all(fd, n_buf, total * sizeof(float)) &&
                  (!has_var || read_all(fd, var_buf, total * sizeof(float)));
  close(fd);

  if (!ok || hdr.data_crc != compute_data_crc(v_buf, n_buf, var_buf)) {
    delete[] v_buf;
    delete[] n_buf;
    delete[] var_buf;
    VOC_PRINTF("AdaptiveVocTable::load CRC mismatch (keeping prior)\n");
    return false;
  }

  // Validate bounds before committing
  const float max_var_bound =
      static_cast<float>((VOC_LEARN_V_MAX - VOC_LEARN_V_MIN) *
                         (VOC_LEARN_V_MAX - VOC_LEARN_V_MIN));
  for (size_t k = 0; k < total; k++) {
    if (!isfinite(v_buf[k]) || v_buf[k] < VOC_LEARN_V_MIN ||
        v_buf[k] > VOC_LEARN_V_MAX || !isfinite(n_buf[k]) || n_buf[k] < 0.0f ||
        n_buf[k] > max_weight_ ||
        (has_var && (!isfinite(var_buf[k]) || var_buf[k] < 0.0f ||
                     var_buf[k] > max_var_bound))) {
      delete[] v_buf;
      delete[] n_buf;
      delete[] var_buf;
      VOC_PRINTF("AdaptiveVocTable::load corrupt node (keeping prior)\n");
      return false;
    }
  }

  for (size_t k = 0; k < total; k++) {
    v_learned_[k] = static_cast<double>(v_buf[k]);
    n_eff_[k] = n_buf[k];
    v_var_[k] = has_var ? var_buf[k] : 0.0f;
  }
  delete[] v_buf;
  delete[] n_buf;
  delete[] var_buf;

  mode_ = hdr.mode;
  obs_count_ = hdr.obs_count;
  obs_time_s_ = hdr.obs_time_s;
  since_save_s_ = 0.0f;
  dirty_ = false;
  loaded_from_flash_ = true;
  return true;
}

bool AdaptiveVocTable::erase_file(const char* path) {
  if (path == nullptr) return false;
  const int rc = unlink(path);
  loaded_from_flash_ = false;
  return (rc == 0 || errno == ENOENT);
}

bool AdaptiveVocTable::maybe_autosave(double dt_s, bool allow_save,
                                      const char* path, const char* tmp_path) {
  if (!dirty_ || !allow_save || !isfinite(dt_s) || dt_s <= 0.0) return false;
  since_save_s_ += static_cast<float>(dt_s);
  if (since_save_s_ >= save_period_s_) {
    return save(path, tmp_path);
  }
  return false;
}

void AdaptiveVocTable::pretty_print() {
  VOC_PRINTF("  AdaptiveVocTable mode=%s(%d) obs=%lu time=%.0fs dirty=%d\n",
             mode_str(), mode_, static_cast<unsigned long>(obs_count_),
             obs_time_s_, dirty_);
  TableInterp2D::pretty_print();
}

void AdaptiveVocTable::pretty_print_status(bool cc_anchored, float quiet_time_s,
                                           double soc, double tb_f,
                                           double voc_stat_f,
                                           double dvoc,
                                           bool vb_disabled) const {
  const double v_pr = interp_prior(soc, tb_f) + dvoc;
  const double v_lr = interp_learned(soc, tb_f) + dvoc;
  const float std_now = interp_std(soc, tb_f);
  const uint16_t total = n1_ * n2_;
#ifdef PARTICLE
  String txBuf = String::format(
      "\nAdaptiveVocTable: mode=%s(%d) mod_code=%d flash=%d dirty=%d "
      "vb_dis=%d\n"
      "  cc_anchored=%d quiet_s=%.1f obs_cnt=%lu obs_min=%.1f "
      "visited=%u/%u W0=%.1f\n"
      "  now: soc=%.4f Tb_f=%.2f voc_stat_f=%.4f prior=%.4f learned=%.4f "
      "err_last=%+.4f rms=%.4f std=%.4f\n",
      mode_str(), mode_, mod_code_, loaded_from_flash_, dirty_, vb_disabled,
      cc_anchored, quiet_time_s, static_cast<unsigned long>(obs_count_),
      obs_time_s_ / 60.0f, visited_nodes(), total, prior_weight_, soc, tb_f,
      voc_stat_f, v_pr, v_lr, last_err_, rms_err(), std_now);
  sendTxBuf(txBuf, true, true);

  txBuf = String::format("  X_SOC[%u] = {", n1_);
  for (uint16_t i = 0; i < n1_; i++) txBuf += String::format("%6.3f, ", x_[i]);
  txBuf += "};\n";
  sendTxBuf(txBuf, true, true);

  txBuf = String::format("  Y_T[%u]   = {", n2_);
  for (uint16_t j = 0; j < n2_; j++) txBuf += String::format("%5.1f, ", y_[j]);
  txBuf += "};\n";
  sendTxBuf(txBuf, true, true);

  sendTxBuf("  v_learned (V):\n", true, true);
  for (uint16_t j = 0; j < n2_; j++) {
    txBuf = String::format("    T=%5.1f: {", y_[j]);
    for (uint16_t i = 0; i < n1_; i++)
      txBuf += String::format("%7.3f, ", v_learned_[j * n1_ + i]);
    txBuf += "},\n";
    sendTxBuf(txBuf, true, true);
  }

  sendTxBuf("  delta = v_learned - v_prior (mV):\n", true, true);
  for (uint16_t j = 0; j < n2_; j++) {
    txBuf = String::format("    T=%5.1f: {", y_[j]);
    for (uint16_t i = 0; i < n1_; i++) {
      const double dmV = (v_learned_[j * n1_ + i] - v_[j * n1_ + i]) * 1000.0;
      txBuf += String::format("%+6.1f, ", dmV);
    }
    txBuf += "},\n";
    sendTxBuf(txBuf, true, true);
  }

  sendTxBuf("  n_eff (eff-min):\n", true, true);
  for (uint16_t j = 0; j < n2_; j++) {
    txBuf = String::format("    T=%5.1f: {", y_[j]);
    for (uint16_t i = 0; i < n1_; i++)
      txBuf += String::format("%5.1f, ", n_eff_[j * n1_ + i]);
    txBuf += "},\n";
    sendTxBuf(txBuf, true, true);
  }

  sendTxBuf("  std = sqrt(v_var) (mV):\n", true, true);
  for (uint16_t j = 0; j < n2_; j++) {
    txBuf = String::format("    T=%5.1f: {", y_[j]);
    for (uint16_t i = 0; i < n1_; i++)
      txBuf += String::format("%5.1f, ", v_std(i, j) * 1000.0f);
    txBuf += "},\n";
    sendTxBuf(txBuf, true, true);
  }
#else
  VOC_PRINTF(
      "\nAdaptiveVocTable: mode=%s(%d) mod_code=%d flash=%d dirty=%d "
      "vb_dis=%d\n"
      "  cc_anchored=%d quiet_s=%.1f obs_cnt=%lu obs_min=%.1f "
      "visited=%u/%u W0=%.1f\n"
      "  now: soc=%.4f Tb_f=%.2f voc_stat_f=%.4f prior=%.4f learned=%.4f "
      "err_last=%+.4f rms=%.4f std=%.4f\n",
      mode_str(), mode_, mod_code_, loaded_from_flash_, dirty_, vb_disabled,
      cc_anchored, quiet_time_s, static_cast<unsigned long>(obs_count_),
      obs_time_s_ / 60.0f, visited_nodes(), total, prior_weight_, soc, tb_f,
      voc_stat_f, v_pr, v_lr, last_err_, rms_err(), std_now);

  VOC_PRINTF("  X_SOC[%u] = {", n1_);
  for (uint16_t i = 0; i < n1_; i++) VOC_PRINTF("%6.3f, ", x_[i]);
  VOC_PRINTF("};\n  Y_T[%u]   = {", n2_);
  for (uint16_t j = 0; j < n2_; j++) VOC_PRINTF("%5.1f, ", y_[j]);
  VOC_PRINTF("};\n");

  VOC_PRINTF("  v_learned (V):\n");
  for (uint16_t j = 0; j < n2_; j++) {
    VOC_PRINTF("    T=%5.1f: {", y_[j]);
    for (uint16_t i = 0; i < n1_; i++)
      VOC_PRINTF("%7.3f, ", v_learned_[j * n1_ + i]);
    VOC_PRINTF("},\n");
  }

  VOC_PRINTF("  delta = v_learned - v_prior (mV):\n");
  for (uint16_t j = 0; j < n2_; j++) {
    VOC_PRINTF("    T=%5.1f: {", y_[j]);
    for (uint16_t i = 0; i < n1_; i++) {
      const double dmV = (v_learned_[j * n1_ + i] - v_[j * n1_ + i]) * 1000.0;
      VOC_PRINTF("%+6.1f, ", dmV);
    }
    VOC_PRINTF("},\n");
  }

  VOC_PRINTF("  n_eff (eff-min):\n");
  for (uint16_t j = 0; j < n2_; j++) {
    VOC_PRINTF("    T=%5.1f: {", y_[j]);
    for (uint16_t i = 0; i < n1_; i++)
      VOC_PRINTF("%5.1f, ", n_eff_[j * n1_ + i]);
    VOC_PRINTF("},\n");
  }

  VOC_PRINTF("  std = sqrt(v_var) (mV):\n");
  for (uint16_t j = 0; j < n2_; j++) {
    VOC_PRINTF("    T=%5.1f: {", y_[j]);
    for (uint16_t i = 0; i < n1_; i++)
      VOC_PRINTF("%5.1f, ", v_std(i, j) * 1000.0f);
    VOC_PRINTF("},\n");
  }
#endif

  print_c_table();
}

void AdaptiveVocTable::print_c_table() const {
#ifdef PARTICLE
  String txBuf = String::format(
      "\n// Paste-ready for Chemistry_BMS.cpp (CHEM == %u):\n"
      "double T_VOC[M_T * N_S] = {\n",
      mod_code_);
  sendTxBuf(txBuf, true, true);
  for (uint16_t j = 0; j < n2_; j++) {
    txBuf = String::format("    // T = %5.1f C\n", y_[j]);
    for (uint16_t i = 0; i < n1_; i++) {
      if (i % 9 == 0) txBuf += "    ";
      const bool is_last = (j == n2_ - 1 && i == n1_ - 1);
      txBuf += String::format("%6.3f%s", v_learned_[j * n1_ + i],
                              is_last ? "" : ",");
      if ((i + 1) % 9 == 0 || i == n1_ - 1) {
        txBuf += "\n";
      } else {
        txBuf += " ";
      }
    }
    sendTxBuf(txBuf, true, true);
  }
  sendTxBuf("};\n", true, true);
#else
  VOC_PRINTF("\n// Paste-ready for Chemistry_BMS.cpp (CHEM == %u):\n",
             mod_code_);
  VOC_PRINTF("double T_VOC[M_T * N_S] = {\n");
  for (uint16_t j = 0; j < n2_; j++) {
    VOC_PRINTF("    // T = %5.1f C\n", y_[j]);
    for (uint16_t i = 0; i < n1_; i++) {
      if (i % 9 == 0) VOC_PRINTF("    ");
      const bool is_last = (j == n2_ - 1 && i == n1_ - 1);
      VOC_PRINTF("%6.3f%s", v_learned_[j * n1_ + i], is_last ? "" : ",");
      if ((i + 1) % 9 == 0 || i == n1_ - 1) {
        VOC_PRINTF("\n");
      } else {
        VOC_PRINTF(" ");
      }
    }
  }
  VOC_PRINTF("};\n");
#endif
}
