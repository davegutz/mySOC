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

#include "VocLearn.h"

#include <math.h>

#include "Sensors.h"
#include "application.h"
#include "command.h"
#include "constants.h"
#include "parameters.h"
#include "subs.h"

extern SavedPars sp;     // Various parameters to be static at system level and
                         // saved through power cycle
extern VolatilePars ap;  // Various adjustment parameters shared at system level
extern CommandPars cp;   // Various parameters shared at system level

// Chemistry: replace static voc_T_ with AdaptiveVocTable seeded from
// assign_voc_soc()
AdaptiveVocTable* Chemistry::install_adaptive_voc() {
  if (!voc_T_) return nullptr;
  if (voc_learn_) return voc_learn_;
  TableInterp2D* old_tab = voc_T_;
  voc_learn_ = new AdaptiveVocTable(
      old_tab->n1(), old_tab->n2(), old_tab->x_ptr(), old_tab->y_ptr(),
      old_tab->v_ptr(), mod_code, old_tab->dx(), old_tab->dy(), old_tab->dz());
  voc_T_ = voc_learn_;
  delete old_tab;
  return voc_learn_;
}

// BatteryMonitor: install learner on Mon and load persisted table from LittleFS
void BatteryMonitor::init_voc_learn() {
  AdaptiveVocTable* vl = chem_.install_adaptive_voc();
  if (!vl) return;
  if (vl->load()) {
    ap.voc_learn_mode(vl->mode());
    sendTxBuf(String::format(
                  "VOC learner loaded from flash: mode=%s(%d) obs=%lu "
                  "visited=%u\n",
                  vl->mode_str(), vl->mode(),
                  static_cast<unsigned long>(vl->obs_count()),
                  vl->visited_nodes()),
              true, IN_SERVICE);
  } else {
    vl->init_mode(ap.voc_learn_mode());
  }
  vl->set_prior_weight(ap.voc_learn_prior_w());
}

// BatteryMonitor: true when Vb is currently modeled (via modeling config or
// signal failure substitution) rather than measured hardware Vb
bool BatteryMonitor::vb_modeled_for_learn(Sensors* Sen) const {
  return Sen->vb_modeled() || sp.mod_vb() ||
         (!ap.fake_faults() &&
          (Sen->Flt->wrap_vb_fa() || Sen->Flt->vb_fa_lt() ||
           Sen->Flt->vb_fail()));
}

// BatteryMonitor: track CC saturation anchor and quiet current dwell timer
void BatteryMonitor::update_voc_learn_quiet(Sensors* Sen, const bool reset_temp,
                                            const bool reset_ekf) {
  const bool vb_disabled = vb_modeled_for_learn(Sen);
  voc_learn_vb_disabled_ = vb_disabled;
  const bool vb_flt_active = !ap.fake_faults() && Sen->Flt->vb_flt();
  if (!vb_disabled && !vb_flt_active && (saturated_ || Sen->saturated())) {
    cc_anchored_ = true;
  }
  const float ib_max_quiet = ap.voc_learn_ib_max();
  if (!reset_temp && !reset_ekf && !cp.soft_reset && !sp.modeling() &&
      !vb_disabled && !vb_flt_active && !bms_off_ && !voltage_low_ &&
      fabs(ib_) <= ib_max_quiet && fabs(ib_dyn_) <= ib_max_quiet) {
    voc_learn_quiet_s_ = min(voc_learn_quiet_s_ + dt_, 1e6f);
  } else {
    voc_learn_quiet_s_ = 0.0f;
  }
}

// BatteryMonitor: gated online observation and periodic LittleFS autosave
void BatteryMonitor::update_voc_learn(Sensors* Sen, const bool reset_temp,
                                      const bool reset_ekf) {
  if (!chem_.voc_learn_) return;
  chem_.voc_learn_->set_prior_weight(ap.voc_learn_prior_w());
  const bool vb_disabled = vb_modeled_for_learn(Sen);
  voc_learn_vb_disabled_ = vb_disabled;
  const bool faults_ok =
      ap.fake_faults() ||
      (!Sen->Flt->vb_flt() && !Sen->Flt->vb_fa_lt() &&
       !Sen->Flt->wrap_vb_fa() && !Sen->Flt->vb_fail() &&
       !Sen->Flt->Tb_flt() && !Sen->Flt->Tb_fa() &&
       !(Sen->Flt->ib_amp_fa() && Sen->Flt->ib_noa_fa()));
  const bool learn_gate =
      !reset_temp && !reset_ekf && !cp.soft_reset && !sp.modeling() &&
      !vb_disabled && !bms_off_ && !voltage_low_ && faults_ok && cc_anchored_ &&
      !saturated_ && !Sen->saturated() &&
      (voc_learn_quiet_s_ >= ap.voc_learn_settle_s()) &&
      (soc_ >= soc_min_) && (soc_ <= 1.02);
  bool accepted = false;
  if (learn_gate) {
    accepted = chem_.voc_learn_->observe(
        soc_, Tb_f_, static_cast<double>(voc_stat_f_) - chem_.dvoc,
        static_cast<double>(dt_ekf_));
  }
  chem_.voc_learn_->maybe_autosave(static_cast<double>(dt_ekf_),
                                   !sp.modeling());
  if (sp.debug() == 38) print_voc_learn_debug(accepted);
}

// BatteryMonitor: live CSV diagnostic printout for vv38
void BatteryMonitor::print_voc_learn_debug(const bool accepted) {
  if (!chem_.voc_learn_) return;
  const double v_pr = chem_.voc_learn_->interp_prior(soc_, Tb_f_) + chem_.dvoc;
  const double v_lr =
      chem_.voc_learn_->interp_learned(soc_, Tb_f_) + chem_.dvoc;
  sendTxBuf(
      String::format(
          "VOCL: t=%10.1f mode=%d soc=%7.4f Tb=%6.2f vsf=%7.4f pr=%7.4f "
          "lr=%7.4f e=%+7.4f ib=%6.2f q_s=%6.1f anch=%d vb_dis=%d acc=%d "
          "cnt=%lu\n",
          c_time_, chem_.voc_learn_->mode(), soc_, Tb_f_, voc_stat_f_, v_pr,
          v_lr, chem_.voc_learn_->last_err(), ib_, voc_learn_quiet_s_,
          cc_anchored_, voc_learn_vb_disabled_, accepted,
          static_cast<unsigned long>(chem_.voc_learn_->obs_count())),
      true, IN_SERVICE);
}

// BatteryMonitor: sync volatile Talk parameters into AdaptiveVocTable
void BatteryMonitor::sync_voc_learn_pars() {
  if (!chem_.voc_learn_) return;
  chem_.voc_learn_->set_mode(ap.voc_learn_mode());
  chem_.voc_learn_->set_prior_weight(ap.voc_learn_prior_w());
}

// BatteryMonitor: reset learned VOC table to prior and remove flash file
void BatteryMonitor::reset_voc_learn() {
  if (!chem_.voc_learn_) return;
  chem_.voc_learn_->reset_to_prior();
  chem_.voc_learn_->erase_file();
  chem_.voc_learn_->init_mode(ap.voc_learn_mode());
  voc_learn_quiet_s_ = 0.0f;
  sendTxBuf("Adaptive VOC table reset to chemistry prior and flash cleared\n",
            true, true);
}

// BatteryMonitor: save learned VOC table to LittleFS flash immediately
bool BatteryMonitor::save_voc_learn() {
  if (!chem_.voc_learn_) return false;
  const bool ok = chem_.voc_learn_->save();
  sendTxBuf(
      String::format("Adaptive VOC table save %s (mode=%s(%d) obs=%lu)\n",
                     ok ? "OK" : "FAILED", chem_.voc_learn_->mode_str(),
                     chem_.voc_learn_->mode(),
                     static_cast<unsigned long>(
                         chem_.voc_learn_->obs_count())),
      true, true);
  return ok;
}

// BatteryMonitor: print learned table, deltas, and node counts for PL
void BatteryMonitor::print_voc_learn() {
  if (!chem_.voc_learn_) {
    sendTxBuf("Adaptive VOC table not installed\n", true, true);
    return;
  }
  chem_.voc_learn_->pretty_print_status(cc_anchored_, voc_learn_quiet_s_, soc_,
                                        Tb_f_, voc_stat_f_, chem_.dvoc,
                                        voc_learn_vb_disabled_);
}

// Talk L<?> command dispatcher
bool recall_L(const char letter_1, BatteryMonitor* Mon) {
  bool found = true;
  switch (letter_1) {
    case ('s'):  // Ls: Save learned VOC table to LittleFS flash
      Mon->save_voc_learn();
      break;

    default:
      found = ap.find_adjust(cp.cmd_str) || sp.find_adjust(cp.cmd_str);
      if (!found)
        Serial.printf("%s NOT FOUND\n", cp.cmd_str.substring(0, 2).c_str());
  }
  return found;
}

// Talk L<?> post-adjustment followup
void followup_L(const char letter_1, BatteryMonitor* Mon) {
  switch (letter_1) {
    case ('m'):  // Lm<>: VOC learn mode (0=off, 1=shadow, 2=active, 3=frozen)
      if (ap.voc_learn_mode_p->success() && Mon->voc_learn()) {
        Mon->voc_learn()->set_mode(ap.voc_learn_mode());
        sendTxBuf(
            String::format("VOC learn mode=%s(%d). Enter 'Ls;' to persist\n",
                           Mon->voc_learn()->mode_str(),
                           Mon->voc_learn()->mode()),
            true, true);
      }
      break;

    case ('w'):  // Lw<>: VOC learn prior pseudo-count W0
      if (ap.voc_learn_prior_w_p->success() && Mon->voc_learn()) {
        Mon->voc_learn()->set_prior_weight(ap.voc_learn_prior_w());
      }
      break;
  }
}

// Talk help section for L<?>
void talkH_voc_learn() {
  sendTxBuf("\nL<?>   Adaptive VOC(soc, Tb) learning\n", true, IN_SERVICE);
  ap.voc_learn_mode_p->print_help();      // Lm
  ap.voc_learn_ib_max_p->print_help();    // Li
  ap.voc_learn_settle_s_p->print_help();  // Lt
  ap.voc_learn_prior_w_p->print_help();   // Lw
  sendTxBuf("  Ls= save learned VOC table to LittleFS flash\n", true,
            IN_SERVICE);
}
