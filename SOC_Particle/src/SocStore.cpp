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

#include "SocStore.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef PARTICLE
struct SocStoreLock {
  RecursiveMutex& m_;
  explicit SocStoreLock(RecursiveMutex& m) : m_(m) { m_.lock(); }
  ~SocStoreLock() { m_.unlock(); }
  SocStoreLock(const SocStoreLock&) = delete;
  SocStoreLock& operator=(const SocStoreLock&) = delete;
};
#define SOC_STORE_PRINTF(...) Serial.printf(__VA_ARGS__)
#define SOC_STORE_LOCK() SocStoreLock lock(mutex_)
#else
#define SOC_STORE_PRINTF(...) printf(__VA_ARGS__)
#define SOC_STORE_LOCK() ((void)0)
#endif

namespace {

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

ssize_t read_up_to(int fd, void* buf, size_t max_len) {
  uint8_t* p = static_cast<uint8_t*>(buf);
  size_t got = 0;
  while (got < max_len) {
    ssize_t n = read(fd, p + got, max_len - got);
    if (n < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (n == 0) break;
    got += static_cast<size_t>(n);
  }
  return static_cast<ssize_t>(got);
}

}  // namespace

SocStore soc_store;

SocStore::SocStore()
    : live_{},
      live_valid_(false),
      has_saved_(false),
      last_saved_soc_(1.0f),
      last_saved_soc_m_(1.0f),
      last_saved_soc_ekf_(1.0f),
      since_save_s_(0.0f),
      boot_restore_sim_(false),
      boot_restore_ekf_(false),
      boot_restore_delta_q_model_(0.0),
      boot_restore_soc_ekf_(1.0f) {
  memset(&live_, 0, sizeof(live_));
}

uint32_t SocStore::crc32_compute(const void* data, size_t len) {
  const uint8_t* bytes = static_cast<const uint8_t*>(data);
  uint32_t crc = ~0u;
  for (size_t i = 0; i < len; i++) {
    crc ^= bytes[i];
    for (int bit = 0; bit < 8; bit++) {
      const uint32_t mask = -(crc & 1u);
      crc = (crc >> 1) ^ (0xEDB88320u & mask);
    }
  }
  return ~crc;
}

uint32_t SocStore::compute_record_crc(SocCheckpoint rec) {
  rec.crc32 = 0u;
  return crc32_compute(&rec, sizeof(rec));
}

uint32_t SocStore::compute_v1_crc(SocCheckpointV1 rec) {
  rec.crc32 = 0u;
  return crc32_compute(&rec, sizeof(rec));
}

bool SocStore::is_valid_values(double delta_q, double delta_q_model, float soc,
                               float soc_m, float soc_ekf, float tb_f) {
  if (!isfinite(delta_q) || delta_q < -1e8 || delta_q > 1e5) return false;
  if (!isfinite(delta_q_model) || delta_q_model < -1e8 ||
      delta_q_model > 1e5) {
    return false;
  }
  if (!isfinite(soc) || soc < -0.5f || soc > 1.2f) return false;
  if (!isfinite(soc_m) || soc_m < -0.5f || soc_m > 1.2f) return false;
  if (!isfinite(soc_ekf) || soc_ekf < -0.5f || soc_ekf > 1.2f) return false;
  if (!isfinite(tb_f) || tb_f < -100.0f || tb_f > 200.0f) return false;
  return true;
}

void SocStore::ensure_parent_dir(const char* path) {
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

bool SocStore::is_valid_record(const SocCheckpoint& rec) {
  if (rec.magic != FILE_MAGIC || rec.version != FILE_VERSION) return false;
  if (rec.crc32 != compute_record_crc(rec)) return false;
  return is_valid_values(rec.delta_q, rec.delta_q_model, rec.soc, rec.soc_m,
                         rec.soc_ekf, rec.tb_f);
}

bool SocStore::write_record_unlocked(const SocCheckpoint& rec, const char* path,
                                     const char* tmp_path) {
  if (path == nullptr || tmp_path == nullptr) return false;
  ensure_parent_dir(tmp_path);
  int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0664);
  if (fd < 0) {
    SOC_STORE_PRINTF("SocStore::save open(%s) failed errno=%d\n", tmp_path,
                     errno);
    return false;
  }
  const bool ok = write_all(fd, &rec, sizeof(rec));
  const int close_rc = close(fd);
  if (!ok || close_rc != 0) {
    unlink(tmp_path);
    SOC_STORE_PRINTF("SocStore::save write failed errno=%d\n", errno);
    return false;
  }
  if (rename(tmp_path, path) != 0) {
    unlink(tmp_path);
    SOC_STORE_PRINTF("SocStore::save rename failed errno=%d\n", errno);
    return false;
  }
  has_saved_ = true;
  last_saved_soc_ = rec.soc;
  last_saved_soc_m_ = rec.soc_m;
  last_saved_soc_ekf_ = rec.soc_ekf;
  since_save_s_ = 0.0f;
  return true;
}

bool SocStore::load(SocCheckpoint* out, const char* path) {
  if (out == nullptr || path == nullptr) return false;
  SOC_STORE_LOCK();
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    return false;  // Not yet saved (expected on first boot)
  }
  uint8_t raw[sizeof(SocCheckpoint)];
  memset(raw, 0, sizeof(raw));
  const ssize_t nread = read_up_to(fd, raw, sizeof(raw));
  close(fd);

  SocCheckpoint rec;
  memset(&rec, 0, sizeof(rec));

  if (nread == static_cast<ssize_t>(sizeof(SocCheckpoint))) {
    memcpy(&rec, raw, sizeof(rec));
    if (!is_valid_record(rec)) {
      SOC_STORE_PRINTF("SocStore::load invalid/corrupt checkpoint (%s)\n",
                       path);
      return false;
    }
  } else if (nread == static_cast<ssize_t>(sizeof(SocCheckpointV1))) {
    SocCheckpointV1 v1;
    memcpy(&v1, raw, sizeof(v1));
    if (v1.magic != FILE_MAGIC || v1.version != FILE_VERSION_V1 ||
        v1.crc32 != compute_v1_crc(v1) ||
        !is_valid_values(v1.delta_q, v1.delta_q, v1.soc, v1.soc, v1.soc,
                         v1.tb_f)) {
      SOC_STORE_PRINTF("SocStore::load invalid/corrupt V1 checkpoint (%s)\n",
                       path);
      return false;
    }
    rec.magic = FILE_MAGIC;
    rec.version = FILE_VERSION;
    rec.reserved = 0u;
    rec.unix_time = v1.unix_time;
    rec.delta_q = v1.delta_q;
    rec.delta_q_model = v1.delta_q;
    rec.soc = v1.soc;
    rec.soc_m = v1.soc;
    rec.soc_ekf = v1.soc;
    rec.tb_f = v1.tb_f;
    rec.crc32 = compute_record_crc(rec);
  } else {
    SOC_STORE_PRINTF("SocStore::load unexpected size %d (%s)\n", (int)nread,
                     path);
    return false;
  }

  *out = rec;
  has_saved_ = true;
  last_saved_soc_ = rec.soc;
  last_saved_soc_m_ = rec.soc_m;
  last_saved_soc_ekf_ = rec.soc_ekf;
  since_save_s_ = 0.0f;
  return true;
}

bool SocStore::save(double delta_q, double delta_q_model, float soc,
                    float soc_m, float soc_ekf, float tb_f, uint32_t unix_time,
                    const char* path, const char* tmp_path) {
  if (!is_valid_values(delta_q, delta_q_model, soc, soc_m, soc_ekf, tb_f)) {
    return false;
  }

  SocCheckpoint rec;
  memset(&rec, 0, sizeof(rec));
  rec.magic = FILE_MAGIC;
  rec.version = FILE_VERSION;
  rec.reserved = 0u;
  rec.unix_time = unix_time;
  rec.delta_q = delta_q;
  rec.delta_q_model = delta_q_model;
  rec.soc = soc;
  rec.soc_m = soc_m;
  rec.soc_ekf = soc_ekf;
  rec.tb_f = tb_f;
  rec.crc32 = compute_record_crc(rec);

  SOC_STORE_LOCK();
  return write_record_unlocked(rec, path, tmp_path);
}

bool SocStore::erase(const char* path) {
  if (path == nullptr) return false;
  SOC_STORE_LOCK();
  const int rc = unlink(path);
  has_saved_ = false;
  live_valid_ = false;
  boot_restore_sim_ = false;
  boot_restore_ekf_ = false;
  since_save_s_ = 0.0f;
  return (rc == 0 || errno == ENOENT);
}

void SocStore::arm_boot_restore(const SocCheckpoint& rec, bool restore_sim,
                                bool restore_ekf) {
  SOC_STORE_LOCK();
  boot_restore_sim_ = restore_sim;
  boot_restore_ekf_ = restore_ekf;
  boot_restore_delta_q_model_ = rec.delta_q_model;
  boot_restore_soc_ekf_ = rec.soc_ekf;
}

void SocStore::update_live(double delta_q, double delta_q_model, float soc,
                           float soc_m, float soc_ekf, float tb_f,
                           uint32_t unix_time, bool allow_save) {
  SOC_STORE_LOCK();
  if (!allow_save ||
      !is_valid_values(delta_q, delta_q_model, soc, soc_m, soc_ekf, tb_f)) {
    live_valid_ = false;
    return;
  }
  memset(&live_, 0, sizeof(live_));
  live_.magic = FILE_MAGIC;
  live_.version = FILE_VERSION;
  live_.reserved = 0u;
  live_.unix_time = unix_time;
  live_.delta_q = delta_q;
  live_.delta_q_model = delta_q_model;
  live_.soc = soc;
  live_.soc_m = soc_m;
  live_.soc_ekf = soc_ekf;
  live_.tb_f = tb_f;
  live_.crc32 = compute_record_crc(live_);
  live_valid_ = true;
}

bool SocStore::maybe_autosave(double dt_s, bool allow_save, const char* path,
                              const char* tmp_path) {
  if (!allow_save || !isfinite(dt_s) || dt_s <= 0.0) return false;
  SOC_STORE_LOCK();
  if (!live_valid_) return false;
  since_save_s_ += static_cast<float>(dt_s);

  const bool initial_due =
      !has_saved_ && (since_save_s_ >= SOC_STORE_MIN_DELTA_PERIOD_S);
  const bool periodic_due = (since_save_s_ >= SOC_STORE_SAVE_PERIOD_S);
  const bool delta_due =
      has_saved_ && (since_save_s_ >= SOC_STORE_MIN_DELTA_PERIOD_S) &&
      (fabsf(live_.soc - last_saved_soc_) >= SOC_STORE_DELTA_SOC ||
       fabsf(live_.soc_m - last_saved_soc_m_) >= SOC_STORE_DELTA_SOC ||
       fabsf(live_.soc_ekf - last_saved_soc_ekf_) >= SOC_STORE_DELTA_SOC);

  if (initial_due || periodic_due || delta_due) {
    return write_record_unlocked(live_, path, tmp_path);
  }
  return false;
}

bool SocStore::flush_live(const char* path, const char* tmp_path) {
  SOC_STORE_LOCK();
  if (!live_valid_) return false;
  return write_record_unlocked(live_, path, tmp_path);
}

#ifdef PARTICLE
namespace {

void soc_store_system_event_handler(system_event_t event, int param) {
  if (event == reset ||
      (event == firmware_update && param == firmware_update_begin)) {
    soc_store.flush_live();
  }
}

}  // namespace

void soc_store_register_reset_hook() {
  System.on(reset | firmware_update, soc_store_system_event_handler);
}
#endif
