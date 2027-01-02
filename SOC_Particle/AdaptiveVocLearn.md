# Online Adaptive VOC(soc, Tb) Table Learning in SOC_Particle

## Abstract

Even when a battery monitor relies on saturation-anchored Coulomb counting as
its primary state-of-charge (SOC) estimator, its secondary Extended Kalman
Filter (EKF) and fault-detection supervisor depend directly on the accuracy of
the open-circuit voltage map, `VOC(soc, Tb)`. Factory or bench-derived lookup
tables drift with cell-to-cell manufacturing spread, installation-specific
wiring/bias offsets, seasonal temperature regimes, and aging. This technical
note documents the `AdaptiveVocTable` subsystem in `SOC_Particle` — an
embedded, flash-persisted, online 2-D lookup table learner that refines
`VOC(soc, Tb)` in the field without disturbing the immutable chemistry prior.
The algorithm synthesizes four established methods: relaxation-gated
observation harvesting, normalized bilinear diagonal recursive least squares
(NLMS/RLS) with Bayesian prior weighting, Huber residual clipping, and Weighted
Pool-Adjacent-Violators (PAVA) isotonic projection.

---

## 1. Motivation and Architectural Overview

In `SOC_Particle`, `BatteryMonitor` (`Mon`) tracks SOC primarily by Coulomb
counting anchored at full-charge saturation, while a 1-state EKF inverts the
2-D `VOC(soc, Tb)` table to cross-check the Coulomb counter and detect sensor
or model faults (see [README_WhitePaper.md](README_WhitePaper.md)). When the
stored `VOC(soc, Tb)` table mismatches the installed battery bank, EKF
residuals grow even when all sensors are healthy, reducing fault-detection
margin.

`AdaptiveVocTable` addresses this by replacing `Chemistry::voc_T_` on `Mon`
only (leaving `BatterySim` on the fixed chemistry model for unbiased closed-loop
testing). Key architectural properties:

- **Drop-in `TableInterp2D` subclass:** Inherits directly from `TableInterp2D`
  ([src/myLibrary/myTables.h](src/myLibrary/myTables.h)), keeping the
  chemistry's fixed breakpoint axes `x_[]` (SOC, up to `MAX_SOC_NODES = 32`)
  and `y_[]` (temperature) unchanged.
- **Immutable prior + adaptive surface:** The base-class array `v_[]` preserves
  the compile-time chemistry prior from `Chemistry::assign_voc_soc()`. Three
  parallel grids are maintained alongside it:
  - `v_learned_[]` — online-refined node voltages (V),
  - `n_eff_[]` — per-node accumulated effective observation time (eff-min),
  - `v_var_[]` — per-node aging-capped accumulated variance of Huber-clipped
    residuals ($\text{V}^2$).
- **Four operating modes (`VocLearnMode`, Talk parameter `Lm`):**

| Mode | Enum | Learns Online? | `interp()` Lookup Source | Intended Use |
| :--- | :--- | :---: | :--- | :--- |
| `0` | `VOC_LEARN_OFF` | No | Prior `v_[]` | Learner completely disabled |
| `1` | `VOC_LEARN_SHADOW` *(default)* | Yes | Prior `v_[]` | Safe background observation & validation |
| `2` | `VOC_LEARN_ACTIVE` | Yes | Learned `v_learned_[]` | Closed-loop field deployment on `Mon` |
| `3` | `VOC_LEARN_FROZEN` | No | Learned `v_learned_[]` | Lock learned table after convergence |

### Implementation Files

| File | Responsibility |
| :--- | :--- |
| [src/AdaptiveVocTable.h](src/AdaptiveVocTable.h) / [src/AdaptiveVocTable.cpp](src/AdaptiveVocTable.cpp) | Core 2-D adaptive table, bilinear update, Huber clipping, Weighted PAVA, LittleFS binary persistence with CRC32, diagnostic printouts |
| [src/VocLearn.h](src/VocLearn.h) / [src/VocLearn.cpp](src/VocLearn.cpp) | `Chemistry::install_adaptive_voc()`, `BatteryMonitor` lifecycle, quiet-dwell & observation gating, autosave hook, Talk `L<?>` commands |
| [src/myLibrary/myTables.cpp](src/myLibrary/myTables.cpp) | `binsearch()` and `tab2()` piecewise-bilinear lookup with boundary clamping |
| [src/Battery.cpp](src/Battery.cpp) | Fast-loop call to `update_voc_learn_quiet()`, EKF-frame call to `update_voc_learn()`, `regauge()` quiet-timer reset |

---

## 2. Table Initialization and Flash Persistence

Initialization follows a deterministic three-stage sequence at boot:

1. **Chemistry prior construction:** `Chemistry::assign_all_chm()`
   ([src/Chemistry_BMS.cpp](src/Chemistry_BMS.cpp)) allocates a standard
   `TableInterp2D` in `voc_T_` populated with the compile-time `X_SOC`, `Y_T`,
   and `T_VOC` arrays for the selected chemistry (`CHEM`).
2. **Adaptive wrapper installation & prior seeding:** Inside `BatteryMonitor`'s
   constructor, `init_voc_learn()` calls `chem_.install_adaptive_voc()`, which
   copies the grid dimensions, axes, prior values, `mod_code`, and table offsets
   (`dx_`, `dy_`, `dz_`) into a new `AdaptiveVocTable`, swaps it into `voc_T_`,
   and deletes the old static table. The `AdaptiveVocTable` constructor calls
   `reset_to_prior()`:
   - `v_learned_[k] = v_[k]` for every node `k`,
   - `n_eff_[k] = 0.0f`,
   - `v_var_[k] = 0.0f`,
   - diagnostic counters (`obs_count_`, `obs_time_s_`, `last_err_`,
     `ema_err2_`, `dirty_`) set to zero/false.
   In `BatteryMonitor`, `cc_anchored_` starts `false` and `voc_learn_quiet_s_`
   starts `0.0f`, preventing any new learning after boot until the Coulomb
   counter has been anchored by a saturation event.
3. **LittleFS flash reload:** `init_voc_learn()` calls `load("/usr/voc_learn.bin")`.
   Before committing any data from flash, `load()` validates:
   - Binary header `magic == 0x564F434C` (`"VOCL"`) and `version == 2`
     (legacy `version == 1` files are also accepted on upgrade, zero-initializing
     `v_var_[]`),
   - Matching `mod_code` (chemistry), dimensions `(n_s, m_t)`, and `grid_crc`
     (CRC32 of the `X_SOC` and `Y_T` breakpoint vectors),
   - Valid `mode <= VOC_LEARN_FROZEN`,
   - Matching `data_crc` (CRC32 over all `v_learned`, `n_eff`, and `v_var` floats),
   - Per-node sanity: every loaded voltage is finite and within
     `[VOC_LEARN_V_MIN, VOC_LEARN_V_MAX]` (`[2.0, 17.0] V`), every
     `n_eff` is in `[0, Wmax]`, and every `v_var` is finite and non-negative.

   If all checks pass, `v_learned_[]`, `n_eff_[]`, `v_var_[]`, `mode_`,
   `obs_count_`, and `obs_time_s_` are restored and `ap.voc_learn_mode` is
   synchronized to the persisted mode. If the file does not exist (first boot) or fails any check
   (e.g., firmware updated the chemistry or breakpoint grid), the table cleanly
   falls back to the seeded chemistry prior and initializes `mode_` from
   `ap.voc_learn_mode()`.

### Atomic Saving and Reset

- **Autosave & manual save:** `maybe_autosave()` writes to flash every
  `VOC_LEARN_SAVE_PERIOD_S` (`1800 s`) whenever `dirty_` is true and
  `!sp.modeling()`. Users can also persist immediately with Talk `Ls` or `w`.
  `save()` writes the complete payload to `/usr/voc_learn.tmp`, closes it, and
  atomically replaces `/usr/voc_learn.bin` via `rename()`, protecting flash
  against mid-write power loss.
- **Manual reset:** Talk command `RL` (`BatteryMonitor::reset_voc_learn()`)
  resets `v_learned_` to the prior, zeroes `n_eff_`, unlinks
  `/usr/voc_learn.bin`, and clears `voc_learn_quiet_s_`.

---

## 3. Observation Gating (Quiet Relaxation and Trust Criteria)

Terminal voltage under load is corrupted by ohmic drop, charge-transfer
polarization, and hysteresis. Conversely, unanchored Coulomb-counted SOC can
contain an arbitrary initial offset. The learner therefore gates observations
strictly before passing them to `AdaptiveVocTable::observe()`.

### 3.1 Quiet Dwell Timer (Fast Loop)

On every fast update cycle, `BatteryMonitor::update_voc_learn_quiet()`
([src/VocLearn.cpp](src/VocLearn.cpp)):
1. Checks whether `Vb` is currently modeled or failed (`vb_modeled_for_learn()`
   — true when `Sen->vb_modeled()`, `sp.mod_vb()`, or, with `!ap.fake_faults()`,
   any of `wrap_vb_fa()`, `vb_fa_lt()`, or `vb_fail()` is active) and whether a
   transient `vb_flt()` is active.
2. Latches `cc_anchored_ = true` once `saturated_` or `Sen->saturated()` is
   observed while real hardware `Vb` is active (not modeled or faulted).
3. Advances `voc_learn_quiet_s_` by `dt_` (capped at `1e6 s`) only while all
   quiet-state conditions hold: no resets (`!reset_temp`, `!reset_ekf`,
   `!cp.soft_reset`), `!sp.modeling()`, real hardware `Vb` (`!vb_disabled` and
   `!vb_flt_active`), `!bms_off_`, `!voltage_low_`, `|ib_| <= Li`, and
   `|ib_dyn_| <= Li` (where `ib_dyn_` is the charge-transfer filtered current,
   default `Li = 2.0 A`). If any condition fails — including when signals fail
   such that `Vb` falls back to modeled `Vb`, or when `BatteryMonitor::regauge()`
   resets the Coulomb counter — `voc_learn_quiet_s_` immediately resets to `0`,
   forcing a fresh `Lt` settle period after `Vb` is restored before learning
   resumes.

### 3.2 Observation Acceptance Gate (EKF Frame)

On each EKF frame (`dt_ekf_`), `BatteryMonitor::update_voc_learn()` evaluates
`learn_gate`:

| Gate Condition | Default / Scope | Rationale |
| :--- | :--- | :--- |
| `is_observing()` | Mode `SHADOW (1)` or `ACTIVE (2)` | Respects `OFF` and `FROZEN` modes |
| `cc_anchored_ == true` | Latched on saturation (real `Vb` only) | Ensures Coulomb-counted `soc_` is referenced to full charge |
| `!saturated_ && !Sen->saturated()` | Active check | Avoids steep float/absorption polarization at top of charge |
| `voc_learn_quiet_s_ >= Lt` | `Lt = 120.0 s` | Allows ohmic and charge-transfer overpotentials (and `voc_stat_f_` after `Vb` restoration) to relax |
| `!reset_temp && !reset_ekf && !cp.soft_reset` | Active check | Excludes initialization transients |
| `!sp.modeling()` | Hardware only | Prevents simulated data from polluting the physical bank's flash table |
| `!vb_disabled` (`!vb_modeled_for_learn()`) | Real hardware `Vb` only | Disables learning whenever `Vb` is substituted with modeled `Vb` (`vb_model_rev_` or `Vb_model_`) until real `Vb` is restored |
| `!bms_off_ && !voltage_low_` | Active check | Excludes BMS-disconnected or collapsed-voltage regimes |
| `faults_ok` | No `vb_flt`, `vb_fa_lt`, `wrap_vb_fa`, `vb_fail`, `Tb_flt`, `Tb_fa`, or dual `ib` fault (when `!ap.fake_faults()`) | Prevents sensor failures from corrupting the table |
| `soc_min_ <= soc_ <= 1.02` | Active SOC band | Keeps observations in the valid operating envelope |
| `x_in in [x_[0] - 0.05, x_[n1-1] + 0.05]` | Inside `observe()` | Rejects wildly out-of-range SOC queries |
| `voc_obs in [2.0, 17.0] V` | Inside `observe()` | Rejects non-physical voltage outliers |

When the gate passes, `observe()` is called with:
- `soc = soc_` (Coulomb-counted SOC fraction),
- `tb_f = Tb_f_` (filtered battery temperature, deg C),
- `voc_obs = voc_stat_f_ - chem_.dvoc` (filtered static OCV with the fixed
  chemistry bias `dvoc` removed, because `Chemistry::lookup_voc()` adds `dvoc`
  back on every lookup),
- `dt_s = dt_ekf_`.

---

## 4. Online Table Update Algorithm

Each accepted observation `(soc, tb_f, voc_obs, dt_s)` updates the learned grid
in four deterministic steps inside `AdaptiveVocTable::observe()`
([src/AdaptiveVocTable.cpp](src/AdaptiveVocTable.cpp)).

### 4.1 Bilinear Cell Localization and Corner Weights

Let $x_{\text{in}} = \text{soc} + dx$ and $y_{\text{in}} = T_{b,f} + dy$.
`binsearch()` locates the bracketing indices $(\text{low}_1, \text{high}_1)$
along `x_[]` with local fraction $dx_1 \in [0, 1]$, and
$(\text{low}_2, \text{high}_2)$ along `y_[]` with local fraction $dx_2 \in [0, 1]$.

The four bilinear basis weights at the enclosing cell corners are:

$$w_{00} = (1 - dx_1)(1 - dx_2), \quad w_{10} = dx_1(1 - dx_2), \quad w_{01} = (1 - dx_1)dx_2, \quad w_{11} = dx_1 dx_2$$

These weights form a compact-support partition of unity ($\sum w_c = 1$,
$w_c \ge 0$). Any corner with $w_c \le 10^{-9}$ is skipped, and duplicate corner
indices (which occur when `binsearch()` clamps on a table boundary so
$\text{low} = \text{high}$) are merged by summing their weights into unique
pairs $(k_u, w_u)$, $u = 1, \dots, n_u$. The squared weight norm is:

$$s_w = \sum_{u=1}^{n_u} w_u^2$$

### 4.2 Robust Residual Clipping (Huber M-Estimation)

The prediction error against the current learned surface is computed and
Huber-clipped to reject single-step voltage glitches or unmodeled transients
(Petrus, 1999):

$$e_{\text{raw}} = v_{\text{obs}} - \text{interp\_learned}(\text{soc}, T_{b,f})$$

$$e = \text{clamp}\!\left(e_{\text{raw}},\; -\delta_e,\; +\delta_e\right), \quad \delta_e = \text{VOC\_LEARN\_MAX\_STEP\_ERR} = 0.50\text{ V}$$

### 4.3 Frame-Rate-Invariant Normalized Bilinear Diagonal-RLS Update

To make convergence independent of the EKF sampling period `dt_ekf_`, elapsed
time is converted into an effective observation weight $\omega$ in units of
effective minutes:

$$\omega = \text{clamp}\!\left(\frac{\Delta t_s}{\tau_{\text{eff}}},\; 0,\; 1\right), \quad \tau_{\text{eff}} = \text{VOC\_LEARN\_TAU\_EFF\_S} = 60.0\text{ s}$$

Each active corner node $k = k_u$ with bilinear weight $w = w_u$ is then
updated by a normalized bilinear diagonal-RLS / NLMS rule (Brown & Harris,
1994; Nelles, 2020):

$$\text{gain}_k = \frac{w}{s_w} \cdot \frac{\omega}{W_0 + n_{\text{eff}}[k] + \omega}$$

$$v_{\text{new}} = v_{\text{learned}}[k] + \text{gain}_k \cdot e$$

$$v_{\text{learned}}[k] \leftarrow \text{clamp}\!\left(v_{\text{new}},\; \max(V_{\min},\, v_{\text{prior}}[k] - \Delta V_{\max}),\; \min(V_{\max},\, v_{\text{prior}}[k] + \Delta V_{\max})\right)$$

$$n_{\text{next}}[k] = \min\!\left(n_{\text{eff}}[k] + \omega w,\; W_{\max}\right), \qquad \alpha_v = \text{clamp}\!\left(\frac{\omega w}{n_{\text{next}}[k]},\; 0,\; 1\right)$$

$$v_{\text{var}}[k] \leftarrow (1 - \alpha_v)\,v_{\text{var}}[k] + \alpha_v\, e^2, \qquad n_{\text{eff}}[k] \leftarrow n_{\text{next}}[k]$$

Key stability and adaptation properties of this formulation:

- **Aging-capped, Huber-clipped per-node variance (`v_var_[k]`):** While
  $n_{\text{eff}}[k] < W_{\max}$, `v_var_[k]` equals the exact weight-accumulated
  mean squared Huber-clipped residual around the interpolated surface
  ($\sum \omega w e^2 / \sum \omega w$), free of cold-start bias and invariant
  to `dt_s`. Once $n_{\text{eff}}[k]$ saturates at $W_{\max}$, it transitions
  smoothly into an EWMA with memory window $W_{\max}$ so per-node scatter tracks
  battery aging without unbounded growth. Single-step glitches are bounded by
  the Huber clip ($\pm\delta_e$). `v_std(i, j)` and `interp_std(soc, Tb_f)`
  return $\sqrt{v_{\text{var}}}$ in Volts.

- **Non-oscillatory convergence:** Evaluating the change in the interpolated
  output at the same query point gives:
  $$\Delta \hat{v} = \sum_{u=1}^{n_u} w_u \cdot \text{gain}_u \cdot e = \left(\sum_{u=1}^{n_u} \frac{w_u^2}{s_w} \cdot \frac{\omega}{W_0 + n_{\text{eff}}[k_u] + \omega}\right) e$$
  Because $\sum_u w_u^2 / s_w = 1$ and each factor
  $\frac{\omega}{W_0 + n_{\text{eff}}[k_u] + \omega} \in (0, 1)$, the effective
  step size at the query point is a strict convex combination in $(0, 1)$. The
  surface always moves smoothly toward $v_{\text{obs}}$ without overshooting,
  both on grid nodes and in cell interiors.
- **Bayesian prior stiffness ($W_0$):** `prior_weight_` (`Lw`, default `4.0`
  eff-min) acts as a prior pseudo-count anchoring each node to `v_prior[k]`.
  Larger $W_0$ makes the table conservative; smaller $W_0$ adapts faster.
- **Aging trackability ($W_{\max}$):** Capping `n_eff[k]` at
  `VOC_LEARN_MAX_W = 200.0` eff-min prevents the learning gain from decaying to
  zero, maintaining a slow steady-state tracking rate (`~1/205` per eff-min) as
  the battery ages.
- **Bounded deviation ($\Delta V_{\max}$):** Each node is clamped within
  `±2.50 V` of its chemistry prior and within `[2.0, 17.0] V`, preventing
  runaway corruption under unforeseen anomalies.

### 4.4 Monotonicity Enforcement via Weighted PAVA

The EKF requires a non-negative, well-conditioned measurement Jacobian
$H = \partial V_{\text{OC}} / \partial \text{SOC} > 0$. Because independent
local node updates on a flat LFP plateau can easily introduce tiny non-monotonic
dips between a visited node and an adjacent unvisited prior node,
`enforce_monotonicity(j)` runs immediately after each update on the 1 or 2
touched temperature rows (`low2`, and `high2` if different).

1. **Skip BMS-off floor:** Scans from `i = 0` upward to find the first active
   SOC index `i_start` where `v_prior[row + i] > VOC_LEARN_FLOOR_V` (`4.05 V`).
2. **Minimum-slope reduction:** Shifts the active row values by the minimum
   allowed slope $m_{\min} = \text{VOC\_LEARN\_MIN\_SLOPE} = 0.005\text{ V/frac}$:
   $$z_k = v_{\text{learned}}[i_{\text{start}} + k] - m_{\min} \cdot x[i_{\text{start}} + k]$$
   Enforcing standard isotonicity $z_0 \le z_1 \le \dots \le z_{m-1}$ is
   algebraically equivalent to enforcing
   $\frac{v_{k+1} - v_k}{x_{k+1} - x_k} \ge m_{\min}$ across every SOC interval.
3. **Weighted Pool-Adjacent-Violators (PAVA):** Solves the exact weighted
   least-squares isotonic projection in $O(n_1)$ time using a stack of pooled
   blocks (Best & Chakravarti, 1990; de Leeuw, Hornik, & Mair, 2009):
   $$\min_{\hat{z}_0 \le \dots \le \hat{z}_{m-1}} \sum_{k=0}^{m-1} \tilde{w}_k (z_k - \hat{z}_k)^2, \qquad \tilde{w}_k = 0.25 + n_{\text{eff}}[i_{\text{start}} + k]$$
   Whenever the top two blocks violate $\bar{z}_{\text{top}-1} > \bar{z}_{\text{top}}$,
   they are merged into a single block with weighted mean
   $\bar{z} = \frac{\sum \tilde{w} z}{\sum \tilde{w}}$. The light floor weight
   `0.25` keeps unvisited nodes (`n_eff = 0`) well-conditioned while allowing
   well-observed nodes (`n_eff >> 0.25`) to dominate and pull unvisited
   neighbors smoothly into monotonicity.
4. **Reconstruction:** Writes back
   $v_{\text{learned}}[i_{\text{start}} + k] = \text{clamp}(\bar{z}_{\text{blk}} + m_{\min} x[i_{\text{start}} + k],\, v_{\text{floor}},\, V_{\max})$.

---

## 5. Interpolation, Surface Smoothness, and Extrapolation

### 5.1 Piecewise-Bilinear Lookup and Derivative

Both `interp_learned(x, y)` and `interp_prior(x, y)` delegate to `tab2()`
([src/myLibrary/myTables.cpp](src/myLibrary/myTables.cpp)):

$$r_0 = v[\text{low}_2, \text{low}_1] + dx_1 \bigl(v[\text{low}_2, \text{high}_1] - v[\text{low}_2, \text{low}_1]\bigr)$$
$$r_1 = v[\text{high}_2, \text{low}_1] + dx_1 \bigl(v[\text{high}_2, \text{high}_1] - v[\text{high}_2, \text{low}_1]\bigr)$$
$$\hat{v}(x, y) = r_0 + dx_2 (r_1 - r_0) + dz$$

`Chemistry::lookup_voc()` then adds `dvoc`. The resulting surface is **$C^0$
continuous** (piecewise bilinear, without spline fitting). The EKF Jacobian
`Battery::calc_soc_voc_slope()` ([src/Battery.cpp](src/Battery.cpp)) computes
a `0.01`-SOC finite difference over `voc_T_->interp()` (backward difference for
`soc > 0.5`, forward difference for `soc <= 0.5`), which stays well-behaved up
to the SOC endpoints and naturally averages across adjacent grid knots.

### 5.2 Why the Learned Surface Remains Smooth

Although no global smoothing kernel or spline regularization is applied, the
learned surface avoids jagged discontinuities for four reasons:

1. **Smooth prior seeding:** Unvisited nodes retain the smooth chemistry prior
   rather than zero values, so visited cells blend continuously into unvisited
   regions across shared edges.
2. **Distributed 4-corner updates:** Interior observations update up to four
   surrounding nodes in proportion to their bilinear weights rather than
   stepping a single nearest neighbor.
3. **Prior and time damping:** $W_0$, $\tau_{\text{eff}} = 60\text{ s}$, and
   Huber clipping ($\pm 0.50\text{ V}$) prevent noisy samples from pulling a
   node abruptly away from its neighbors.
4. **Weighted PAVA along SOC:** Eliminates local inversions along each updated
   temperature row and propagates large shifts gently into lightly-weighted
   unvisited SOC neighbors.

*Limitation on the temperature axis:* PAVA and updates do not couple across
non-adjacent temperature rows; only the 1–2 rows bracketing the observed
`Tb_f_` are updated, and transitions between visited and unvisited temperature
bands rely solely on bilinear interpolation.

### 5.3 Extrapolation Behavior (Flat Clamping)

`binsearch()` natively **clamps** out-of-range inputs to the nearest boundary
breakpoint (`dx = 0`, `low = high = 0` or `n - 1`). Consequently:

- **Lookup extrapolation:** Beyond `[X_SOC[0], X_SOC[N_S-1]]` or
  `[Y_T[0], Y_T[M_T-1]]`, `tab2()` performs **constant (zero-order hold)
  clamping**, not linear slope extrapolation.
- **Learning at boundaries:**
  - *SOC:* `observe()` rejects points more than `0.05` outside the SOC axis,
    and `learn_gate` bounds `soc_min_ <= soc_ <= 1.02`. Valid points slightly
    above `X_SOC[N_S-1]` (e.g., `1.00 < soc <= 1.02`) clamp to the top SOC
    node, merge duplicate corner indices, and update that boundary node
    directly.
  - *Temperature:* `observe()` does not reject out-of-range temperatures; values
    below `Y_T[0]` or above `Y_T[M_T-1]` clamp to the edge temperature row and
    update that boundary row directly.

---

## 6. Runtime Interface, Defaults, and Diagnostics

### Talk Commands

| Command | Action |
| :--- | :--- |
| `Lm<0..3>` | Set operating mode (`0=OFF`, `1=SHADOW`, `2=ACTIVE`, `3=FROZEN`) |
| `Li<A>` | Set quiet current gate threshold (`0.05..20.0 A`, default `2.0 A`) |
| `Lt<s>` | Set quiet dwell settle time (`0..1800 s`, default `120.0 s`) |
| `Lw<min>` | Set prior pseudo-count $W_0$ (`0.5..100.0` eff-min, default `4.0`) |
| `Ls` / `w` | Save learned VOC table to LittleFS flash immediately |
| `PL` | Print status, `v_learned`, `v_learned - v_prior` (mV), `n_eff`, `std = sqrt(v_var)` (mV), and a paste-ready C `T_VOC` table |
| `RL` | Reset learned table back to chemistry prior and erase `/usr/voc_learn.bin` |
| `vv38` | Stream live `VOCL:` diagnostic CSV lines on every EKF frame |

### Compile-Time Defaults ([src/AdaptiveVocTable.h](src/AdaptiveVocTable.h))

| Macro | Default | Meaning |
| :--- | :---: | :--- |
| `VOC_LEARN_MODE` | `1` (`SHADOW`) | Initial mode when no flash file is loaded |
| `VOC_LEARN_IB_MAX` | `2.0 A` | Quiet current gate per 12 V unit (`ib_` and `ib_dyn_`) |
| `VOC_LEARN_SETTLE_S` | `120.0 s` | Quiet dwell duration required before accepting observations |
| `VOC_LEARN_PRIOR_W` | `4.0` eff-min | Bayesian prior pseudo-count $W_0$ |
| `VOC_LEARN_MAX_W` | `200.0` eff-min | Steady-state cap $W_{\max}$ on `n_eff` |
| `VOC_LEARN_TAU_EFF_S` | `60.0 s` | Seconds per `1.0` effective observation |
| `VOC_LEARN_MAX_STEP_ERR` | `0.50 V` | Huber clip bound on single-step residual |
| `VOC_LEARN_MAX_DELTA_V` | `2.50 V` | Max allowed deviation from prior node `v_[k]` |
| `VOC_LEARN_MIN_SLOPE` | `0.005 V/frac` | Minimum active `dV/dSOC` slope enforced by PAVA |
| `VOC_LEARN_FLOOR_V` | `4.05 V` | Prior-table BMS-off floor threshold skipped by PAVA |
| `VOC_LEARN_V_MIN` / `V_MAX` | `2.0 V` / `17.0 V` | Absolute physical voltage bounds |
| `VOC_LEARN_SAVE_PERIOD_S` | `1800.0 s` | Periodic LittleFS autosave interval when dirty |

---

## 7. References

### Relaxation Gating and Online OCV Estimation in BMS
- Texas Instruments (2006). *Theory and Implementation of Impedance Track™
  Battery Fuel-Gauging Algorithm in bq20zxx Product Family.* Application Report
  SLUA364. ([Online PDF](https://www.ti.com/lit/pdf/slua364) |
  [Local PDF](Battery%20State/Learn/2006%20TI%20SLUA364%20Theory%20and%20Implementation%20of%20Impedance%20Track%20bq20zxx.pdf))
- Texas Instruments (2008). *Theory and Implementation of Impedance Track™
  Battery Fuel-Gauging Algorithm in bq2750x Family.* Application Report
  SLUA450. ([Online PDF](https://www.ti.com/lit/pdf/slua450) |
  [Local PDF](Battery%20State/Learn/2008%20TI%20SLUA450%20Theory%20and%20Implementation%20of%20Impedance%20Track%20bq2750x.pdf))
- Waag, W., Sauer, D. U. (2013). "Adaptive estimation of the electromotive
  force of the lithium-ion battery after current interruption for an accurate
  state-of-charge and capacity determination." *Applied Energy*, 111, 416–427.
  [DOI: 10.1016/j.apenergy.2013.05.001](https://doi.org/10.1016/j.apenergy.2013.05.001)
- He, H., Xiong, R., Guo, H. (2012). "Online estimation of model parameters and
  state-of-charge of LiFePO4 batteries in electric vehicles." *Applied Energy*,
  89(1), 413–420.
  [DOI: 10.1016/j.apenergy.2011.08.005](https://doi.org/10.1016/j.apenergy.2011.08.005)
- Plett, G. L. (2015). *Battery Management Systems, Volume I: Battery
  Modeling.* Artech House.
  ([Local PDF](Battery%20State/EKF/2015%20Plett%20-%20Battery%20Management%20Systems,%20Volume%201%20Battery%20Modeling%20Battery%20Modeling%20-%20PDF%20Room.pdf))

### Bilinear Adaptive Lookup Tables and Normalized LMS / RLS Weighting
- Brown, M., Harris, C. J. (1994). *Neurofuzzy Adaptive Modelling and Control.*
  Prentice Hall. (B-spline / piecewise-bilinear associative memory networks and
  normalized LMS weight updates.)
- Nelles, O. (2020). *Nonlinear System Identification: From Classical
  Approaches to Neural Networks, Fuzzy Models, and Gaussian Processes* (2nd
  ed.), Chapter 10: "Linear, Polynomial, and Look-Up Table Models." Springer.
  [DOI: 10.1007/978-3-030-47439-3](https://doi.org/10.1007/978-3-030-47439-3)
- MathWorks. *Adaptive Lookup Table (nD Stair-Fit)* — Sample Mean and Sample
  Mean with Forgetting algorithms, Simulink Design Optimization Documentation.
  [Online Docs](https://www.mathworks.com/help/sldo/ref/adaptivelookuptablendstairfit.html)

### Robust Residual Clipping (Huber M-Estimation)
- Huber, P. J. (1964). "Robust estimation of a location parameter." *The Annals
  of Mathematical Statistics*, 35(1), 73–101.
  [DOI: 10.1214/aoms/1177703732](https://doi.org/10.1214/aoms/1177703732)
  (Open access via Project Euclid)
- Petrus, P. (1999). "Robust Huber adaptive filter." *IEEE Transactions on
  Signal Processing*, 47(4), 1129–1133.
  [DOI: 10.1109/78.752610](https://doi.org/10.1109/78.752610)
- Zou, Y., Chan, S. C., Ng, T. S. (2000). "Least mean M-estimate algorithms for
  robust adaptive filtering in impulse noise." *IEEE Transactions on Circuits
  and Systems II: Analog and Digital Signal Processing*, 47(12), 1564–1569.
  [DOI: 10.1109/82.899657](https://doi.org/10.1109/82.899657)

### Weighted Pool-Adjacent-Violators (PAVA) and Isotonic Regression
- Best, M. J., Chakravarti, N. (1990). "Active set algorithms for isotonic
  regression; A unifying framework." *Mathematical Programming*, 47(1–3),
  425–439.
  [DOI: 10.1007/BF01580873](https://doi.org/10.1007/BF01580873)
- de Leeuw, J., Hornik, K., Mair, P. (2009). "Isotone optimization in R:
  Pool-adjacent-violators algorithm (PAVA) and active set methods." *Journal of
  Statistical Software*, 32(5), 1–24.
  [DOI: 10.18637/jss.v032.i05](https://doi.org/10.18637/jss.v032.i05) |
  [Local PDF](Battery%20State/Learn/2009%20de%20Leeuw%20Hornik%20Mair%20Isotone%20Optimization%20in%20R%20PAVA.pdf)
