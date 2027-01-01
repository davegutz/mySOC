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
#include "chitchat.h"

#include "../command.h"
#include "../debug.h"
#include "../parameters.h"
#include "../subs.h"
#include "application.h"
#include "followup.h"
#include "help.h"
#include "recall_H.h"
#include "../SocStore.h"
#include "../VocLearn.h"
#include "recall_P.h"
#include "recall_R.h"
#include "recall_X.h"

extern SavedPars sp;     // Various parameters to be static at system level and
                         // saved through power cycle
extern VolatilePars ap;  // Various adjustment parameters shared at system level
extern CommandPars cp;   // Various parameters shared at system level
extern Flt_st mySum[NSUM];  // Summaries for saving charge history
extern PublishPars pp;  // For publishing

// Clear adjustments that should be benign if done instantly
void benign_zero(BatteryMonitor* Mon, Sensors* Sen)  // BZ
{
  // Snapshots
  cp.cmd_summarize();  // Hs
  cp.cmd_summarize();  // Hs
  cp.cmd_summarize();  // Hs
  cp.cmd_summarize();  // Hs

  // Model
  ap.slr_res_p->print_adj_print(1.f);          // Sr 1
  ap.cut_test_p->print_adj_print(false);       // Xc 0
  sp.cutback_gain_slr_p->print_adj_print(1);   // Sk 1
  ap.hys_state_p->print_adj_print(0.f);        // SH 0

  // Injection
  ap.ib_amp_add_p->print_adj_print(0.f);       // Dm 0
  ap.ib_noa_add_p->print_adj_print(0.f);       // Dn 0
  sp.ib_bias_all_p->print_adj_print(0.f);      // DI 0
  ap.vb_add_p->print_adj_print(NOM_VB_ADD);    // Dv 0
  Sen->Sim->put_dx_voc(ap.ds_voc_soc());

  ap.Tb_bias_model_p->print_adj_print(TB_BIAS);                         // D^
  ap.Tc_bias_model_p->print_adj_print(TC_BIAS);                         // D<
  ap.dv_voc_soc_p->print_adj_print(NOM_DY);                             // Dy
  ap.vc_add_p->print_adj_print(NOM_VC_ADD);                             // D3
  ap.ib_max_amp_p->print_adj_print(IB_ABS_MAX_AMP / NP / SIZE_MARG);    // Mm 0
  ap.ib_min_amp_p->print_adj_print(-(IB_ABS_MAX_AMP / NP / SIZE_MARG)); // Mn 0
  ap.ib_max_noa_p->print_adj_print(IB_ABS_MAX_NOA / NP / SIZE_MARG);    // Nm 0
  ap.ib_min_noa_p->print_adj_print(-(IB_ABS_MAX_NOA / NP / SIZE_MARG)); // Nn 0

  // Noise
  ap.Tb_noise_amp_p->print_adj_print(TB_NOISE);          // DT 0
  ap.Tc_noise_amp_p->print_adj_print(TC_NOISE);          // DE 0
  ap.Vb_noise_amp_p->print_adj_print(VB_NOISE);          // DV 0
  ap.Ib_amp_noise_amp_p->print_adj_print(IB_AMP_NOISE);  // DM 0
  ap.Ib_noa_noise_amp_p->print_adj_print(IB_NOA_NOISE);  // DN 0

  // EKF
  // ap.eframe_mult() = max(min(EKF_EFRAME_MULT, UINT8_MAX), 0); // ED

  // Fault logic
  ap.ib_diff_slr_p->print_adj_print(1.f);         // Fd 1
  ap.fake_faults_p->print_adj_print(false);       // Ff 0
  sp.ib_force_p->print_adj_print(IB_FORCE);       // si IB_FORCE
  ap.ewhi_slr_p->print_adj_print(FI_NOM);         // Fi
  ap.ewlo_slr_p->print_adj_print(FO_NOM);         // Fo
  ap.ib_quiet_slr_p->print_adj_print(1.f);        // Fq 1
  ap.disab_ib_fa_p->print_adj_print(false);       // FI 0
  ap.disab_tb_fa_p->print_adj_print(false);       // FT 0
  ap.disab_tc_fa_p->print_adj_print(false);       // FC 0
  ap.dis_vb_fa_lt_p->print_adj_print(false);      // FV 0
}

// Prioritize commands to describe.  asap_str queue almost always run.  Others
// only with chitchat Freezing with ctl_str bypasses the rest queues are allowed
// to keep building
void chatter() {
  if (!cp.cmd_str.length() && !cp.freeze_queues) {
    // Always pull from control and asap if available and run them
    if (cp.ctl_str.length()) {
      cp.cmd_str = chat_cmd_from(&cp.ctl_str);
    }

    else if (cp.asap_str.length()) {
      cp.cmd_str = chat_cmd_from(&cp.asap_str);
    }

    // Otherwise run the other queues when chitchat frame is running
    else if (cp.chitchat) {
      if (cp.soon_str.length()) {
        cp.cmd_str = chat_cmd_from(&cp.soon_str);
      }

      else if (cp.queue_str.length()) {
        cp.cmd_str = chat_cmd_from(&cp.queue_str);
      }

      else if (cp.last_str.length()) {
        cp.cmd_str = chat_cmd_from(&cp.last_str);
      }
    }
  }

#ifdef SOFT_DEBUG_QUEUE
  if (cp.chitchat || (cp.freeze_queues && cp.chitchat && cp.asap_str.length()) ||
      (!cp.freeze_queues && cp.asap_str.length()))
    debug_queue("chatter exit");
#endif

  return;
}

// Parse commands to queue strings
void chit(const String from, const urgency when) {
#ifdef SOFT_DEBUG_QUEUE
  Serial.printf("chit enter: urgency %d adding [%s] \n", when, from.c_str());
#endif

  if (when == CONTROL)  // 1
  {
    add_verify(&cp.ctl_str, from);
  }

  else if (when == ASAP)  // 2
  {
    add_verify(&cp.asap_str, from);
  }

  else if (when == SOON)  // 3
  {
    add_verify(&cp.soon_str, from);
  }

  else if (when == QUEUE)  // 4
  {
    add_verify(&cp.queue_str, from);
  }

  else if (when == LAST)  // 5
  {
    add_verify(&cp.last_str, from);
  }

  else if (when == INCOMING)  // 0
  {
    add_verify(&cp.queue_str, from);
  }

  else  // Add it to default queue.  Don't drop stuff
  {
    add_verify(&cp.queue_str, from);
  }

#ifdef SOFT_DEBUG_QUEUE
  if (cp.chitchat || cp.ctl_str.length() || cp.asap_str.length())
    debug_queue("chit exit");
#endif
}

// Parse inputs to queues
bool chitter(const bool chitchat, BatteryMonitor* Mon, Sensors* Sen) {
  urgency request;
  String nibble;
  // Since this is first procedure in chitchat sequence, note the state of
  // chitchat frame
  cp.chitchat = chitchat;

  // When info available
  bool has_input = false;
  {
    ScopedMutexLock lock(inp_mutex);
    has_input = (cp.inp_str.length() > 0);
    if (has_input) {
      // Strip out first control input and reach ahead to describe() to execute
      // it Assumes ctl cmds are not stacked.   Recode if you need to
      cp.ctl_str = chit_nibble_ctl();
    }
  }

  if (has_input) {
    if (cp.ctl_str.length()) {
      cp.cmd_str = cp.ctl_str;
      cp.ctl_str = "";
#ifdef SOFT_DEBUG_QUEUE
      debug_queue("chitter control:");
#endif
      describe(Mon, Sen, &pp.pubList);  // may set cp.freeze_queues
#ifdef SOFT_DEBUG_QUEUE
      debug_queue("chitter control response:");
#endif
    }

    // Then continue with ctl_str stripped off (assuming just one)
    if (!cp.freeze_queues) {
      nibble = "";
      {
        ScopedMutexLock lock(inp_mutex);
        if (cp.inp_str.length()) {
          nibble = chit_nibble_inp();
        }
      }
      if (nibble.length()) {
        request = chit_classify_nibble(&nibble);

        // Deal with each int(request).  Strip off to use up to ';'.  Leave the
        // rest for next iteration
        switch (int(request)) {
          case (INCOMING):  // 0, really not used until chatter and then as a
                            // placeholder
            chit(nibble, INCOMING);
            break;

          case (CONTROL):  // 1
            chit(nibble, CONTROL);
            break;

          case (ASAP):  // 2
            chit(nibble, ASAP);
            break;

          case (SOON):  // 3
            chit(nibble, SOON);
            break;

          case (QUEUE):  // 4
            chit(nibble, QUEUE);
            break;

          case (NEW):  // 5
            chit(nibble, QUEUE);
            break;

          case (LAST):  // 6
            chit(nibble, LAST);
            break;

          default:  // Never drop a chit
            chit(nibble, INCOMING);
            break;
        }
      }
    }

#ifdef SOFT_DEBUG_QUEUE
    if (cp.chitchat || cp.asap_str.length()) debug_queue("chitter exit");
#endif
  }
  return cp.cmd_str.length() || cp.ctl_str.length() || cp.asap_str.length() ||
         (cp.chitchat && (cp.soon_str.length() || cp.queue_str.length() ||
                          cp.last_str.length()));
}

// Decode key
urgency chit_classify_nibble(String* nibble) {
  char key = nibble->charAt(0);
  urgency result;

  // Validate
  if (key == '>' || key == ';') {
    *nibble =
        nibble->substring(1);  // Delete any leading 'junk' and redefine key
    key = nibble->charAt(0);
  }

  // Classify
  if (key == 'c') {
    result = CONTROL;
  } else if (key == '-' && nibble->charAt(1) != 'c') {
    *nibble = nibble->substring(1);  // Delete the leading '-'
    result = CONTROL;
  } else if (key == '-') {
    *nibble = nibble->substring(1);  // Delete the leading '-'
    result = ASAP;
  } else if (key == '+') {
    *nibble = nibble->substring(1);  // Delete the leading '+'
    result = QUEUE;
  } else if (key == '*') {
    *nibble = nibble->substring(1);  // Delete the leading '*'
    result = SOON;
  } else if (key == '<') {
    *nibble = nibble->substring(1);  // Delete the leading '<'
    result = LAST;
  } else {
    result = NEW;
  }

  return result;
}

// Get next item up to next ';'
String chit_nibble_inp() {
  int semi_loc = cp.inp_str.indexOf(';');
  if (semi_loc < 0) {
    String nibble = cp.inp_str;
    nibble.replace(" ", "");
    cp.inp_str = "";
    return nibble;
  }

  String nibble =
      cp.inp_str.substring(0, semi_loc + 1);  // 2nd index is exclusive
  nibble.replace(" ", "");                    // Strip blanks

  cp.inp_str = cp.inp_str.substring(semi_loc + 1);  // +1 to grab the semi-colon

  return nibble;
}

// Get 'c?' up to next ';' and leave the rest in inp_str
// Urgency characters not required and assumed not there.  Would cause update
// delay if they are.
String chit_nibble_ctl() {
  String nibble = "";
  if (cp.inp_str.charAt(0) == 'c') {
    int semi_loc = cp.inp_str.indexOf(';');
    if (semi_loc < 0) {
      nibble = cp.inp_str;
      cp.inp_str = "";
    } else {
      nibble = cp.inp_str.substring(0, semi_loc + 1);  // 2nd index is exclusive
      cp.inp_str =
          cp.inp_str.substring(semi_loc + 1);  // +1 to grab the semi-colon
    }
  }
  return nibble;
}

// Start over with clean queues
void clear_queues() {
  ap.until_q(0UL);
  cp.cmd_str = "";
  cp.last_str = "";
  cp.queue_str = "";
  cp.soon_str = "";
  cp.asap_str = "";
  cp.freeze_queues = false;
  chit("XS;vv0;Dh;", ASAP);  // quiet with nominal chitchat rate
  Serial.printf("\nCLEARED queues\n");
}

// Limited echoing of BLE commands available
void cmd_echo(urgency request) {
  if (int(request) == 0)
    sendTxBuf(String::format("cmd: %s\n", cp.cmd_str.c_str()), true,
              true);
  else
    sendTxBuf(
        String::format("echo: %s, %d\n", cp.cmd_str.c_str(), int(request)),
        true, true);
}

// Run the commands
void describe(BatteryMonitor* Mon, Sensors* Sen, Publish* pubList) {
  int INT_in = -1;
  bool found = false;
  uint16_t modeling_past = sp.modeling();
  char letter_0 = '\0';
  char letter_1 = '\0';
  String value = "";

  // Command available to apply
  if (cp.cmd_str.length()) {
    // Now we know the letters
    letter_0 = cp.cmd_str.charAt(0);
    letter_1 = cp.cmd_str.charAt(1);
    value = cp.cmd_str.substring(2);
    cmd_echo(INCOMING);

    switch (letter_0) {
      case ('b'):  // Fault buffer
        switch (letter_1) {
          case ('d'):  // bd: fault buffer dump
            print_battery_header();
            print_battery_serial();
            Serial.printf("\n");
            sp.print_history_array();
            sp.print_fault_header(&pp.pubList);
            sp.print_fault_array();
            sp.print_fault_header(&pp.pubList);
            break;

          case ('h'):  // bh: History buffer reset
            sp.reset_his();
            break;

          case ('r'):  // br: Fault buffer reset
            sp.reset_flt();
            break;

          case ('R'):  // bR: Reset all buffers
            sp.reset_flt();
            sp.reset_his();
            break;

          default:
            found = ap.find_adjust(cp.cmd_str) || sp.find_adjust(cp.cmd_str);
            if (!found)
              Serial.printf("%s NOT FOUND\n",
                            cp.cmd_str.substring(0, 2).c_str());
        }
        break;

      case ('B'):
        switch (letter_1) {
          case ('Z'):  // BZ :  Benign zeroing of settings to make clearing test
                       // easier
            benign_zero(Mon, Sen);
            break;

          default:
            found = ap.find_adjust(cp.cmd_str) || sp.find_adjust(cp.cmd_str);
            if (!found)
              Serial.printf("%s NOT FOUND\n",
                            cp.cmd_str.substring(0, 2).c_str());
        }
        break;

      case ('c'):  // c:  control
        switch (letter_1) {
          case ('c'):  // cc:  clear queues
            Serial.printf("***CLEAR QUEUES\n");
            clear_queues();
            break;

          case ('f'):  // cf:  freeze queues
            Serial.printf("***FREEZE QUEUES\n");
            cp.freeze_queues = true;
            break;

          case ('u'):  // cu:  unfreeze queues
            Serial.printf(
                "***UNFREEZE QUEUES.  If runing with XQ use 'cc' instead\n");
            if (ap.until_q() == 0UL) cp.freeze_queues = false;
            break;

          default:
            found = ap.find_adjust(cp.cmd_str) || sp.find_adjust(cp.cmd_str);
            if (!found)
              Serial.printf("%s NOT FOUND\n",
                            cp.cmd_str.substring(0, 2).c_str());
        }
        break;

      case ('H'):  // History
        found = recall_H(letter_1, Mon, Sen);
        break;

      case ('L'):  // Adaptive VOC(soc, Tb) learning
        found = recall_L(letter_1, Mon);
        break;

      case ('P'):
        found = recall_P(letter_1, Mon, Sen, pubList, value);
        break;

      case ('Q'):  // Q:  quick critical
        debug_qs(Mon, Sen);
        debug_q(Mon, Sen);
        break;

      case ('R'):
        found = recall_R(letter_1, Mon, Sen);
        break;

      // Photon 2 O/S waits 10 seconds between backup SRAM saves.  To save time,
      // you can get in the habit of pressing 'w;' This was not done for all
      // passes just to save only when an adjustment change verified by user (*
      // parameters), to avoid SRAM life impact.
      case ('w'):  // w:  confirm write * adjustments to to SRAM
        System.backupRamSync();
        sp.sync_sram();
        if (Mon->voc_learn() && Mon->voc_learn()->dirty() && !sp.modeling()) {
          Mon->save_voc_learn();
        }
        if (!sp.modeling()) {
          soc_store.save(Mon->delta_q(), Sen->Sim->delta_q(),
                         static_cast<float>(Mon->soc()),
                         static_cast<float>(Sen->Sim->soc()),
                         static_cast<float>(Mon->soc_ekf()),
                         static_cast<float>(Sen->Tb_f()),
                         max(sp.Time_now(), (uint32_t)Time.now()));
        }
        sendTxBuf(String::format("SAVED * now dirty=%d\n", sp.dirty()), true, true);
        break;

      case ('W'):  // W<>:  wait.  Skip
        if (cp.cmd_str.substring(1).length()) {
          INT_in = cp.cmd_str.substring(1).toInt();
          constexpr int MAX_WAIT_CHITS = 200;
          if (INT_in > MAX_WAIT_CHITS) INT_in = MAX_WAIT_CHITS;
          if (INT_in > 0) {
            for (int i = 0; i < INT_in; i++) {
              chit("W;", SOON);
            }
          }
        } else {
          Serial.printf("..Wait.\n");
        }
        break;

      case ('X'):
        found = recall_X(letter_1, Mon, Sen);
        break;

      case ('h'):  // h: help
        talkH(Mon, Sen);
        break;

      default:
        found = ap.find_adjust(cp.cmd_str) || sp.find_adjust(cp.cmd_str);
        if (!found)
          Serial.printf("%s NOT FOUND\n", cp.cmd_str.substring(0, 2).c_str());
    }

    ///////////PART 2/////// There may be followup to structures or new commands
    followup(letter_0, letter_1, Mon, Sen, modeling_past);

    // cmd_str has been applied.  Release the lock on cmd_str
    cp.cmd_str = "";
  }
}
