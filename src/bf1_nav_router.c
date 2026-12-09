#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <string.h>
#include <stdlib.h>
#include "bf1_nav_router.h"
#include "bf1_detour_nav.h"
#include "bf1_hal.h"
#include "hpa_nav_core.h"

enum { BF1_NAV_TICK_BUDGET_US = 3500 }; /* Max 3.5ms/tick for sync HPA* solves to prevent capture spikes */

static volatile LONG g_nav_mode           = BF1_NAV_MODE_HYBRID;
static bool          g_flow_fallback_hpa  = true;
static bool          g_hpa_smoothing      = true;
static volatile LONG g_hybrid_flow_served = 0;
static volatile LONG g_hybrid_hpa_served  = 0;

static _Thread_local uint64_t g_budget_tick     = ~(uint64_t)0;
static _Thread_local int64_t  g_budget_spent_us = 0;
static _Thread_local int32_t  g_budget_solves   = 0;

static bool hpa_try_with_budget(Bf1Addr query, int32_t *out_state) {
  uint64_t tick = bf1_hal_tick();
  if (tick != g_budget_tick) {
    g_budget_tick     = tick;
    g_budget_spent_us = 0;
    g_budget_solves   = 0;
  }
  /* Guarantee at least 1 solve per tick; defer excess sector-flip bursts to next 30Hz tick */
  if (g_budget_solves > 0 && g_budget_spent_us >= BF1_NAV_TICK_BUDGET_US) {
    if (out_state) *out_state = 0; /* native "in progress" — resume cleanly next tick */
    return true;
  }
  LARGE_INTEGER t0, t1, freq;
  QueryPerformanceCounter(&t0);
  bool solved = bf1_hpa_nav_try_step(query, out_state);
  QueryPerformanceCounter(&t1);
  QueryPerformanceFrequency(&freq);
  if (freq.QuadPart > 0) {
    g_budget_spent_us += (t1.QuadPart - t0.QuadPart) * 1000000LL / freq.QuadPart;
  }
  g_budget_solves++;
  return solved;
}

void bf1_nav_router_init(const Bf1ProBotConfig *cfg) {
  bf1_detour_nav_init(cfg);
  bf1_flow_nav_init(cfg);
  bf1_hpa_nav_init(cfg);
  if (cfg) {
    InterlockedExchange(&g_nav_mode, (LONG)cfg->nav_mode);
    g_flow_fallback_hpa = cfg->flow_fallback_to_hpa;
    g_hpa_smoothing     = cfg->hpa_nav_smoothing;
  } else {
    InterlockedExchange(&g_nav_mode, BF1_NAV_MODE_HYBRID);
    g_flow_fallback_hpa = true;
    g_hpa_smoothing     = true;
  }
}

void bf1_nav_router_shutdown(void) {
  bf1_detour_nav_shutdown();
  bf1_flow_nav_shutdown();
  bf1_hpa_nav_shutdown();
}

void bf1_nav_router_set_mode(Bf1NavMode mode) {
  InterlockedExchange(&g_nav_mode, (LONG)mode);
}

Bf1NavMode bf1_nav_router_get_mode(void) {
  return (Bf1NavMode)InterlockedCompareExchange(&g_nav_mode, 0, 0);
}

bool bf1_nav_router_try_step(Bf1Addr query, Bf1NavIntent intent, int32_t *out_state) {
  Bf1NavMode mode = bf1_nav_router_get_mode();
  if (mode == BF1_NAV_MODE_NATIVE) return false;

  if (mode == BF1_NAV_MODE_DETOUR || bf1_detour_nav_is_rally_active()) {
    if (bf1_detour_nav_try_step(query, out_state)) return true;
    if (mode == BF1_NAV_MODE_DETOUR) {
      return hpa_try_with_budget(query, out_state);
    }
  }

  if (mode == BF1_NAV_MODE_HPA) {
    return hpa_try_with_budget(query, out_state);
  }

  if (mode == BF1_NAV_MODE_FLOWFIELD) {
    if (bf1_flow_nav_try_step(query, out_state)) return true;
    if (g_flow_fallback_hpa && hpa_try_with_budget(query, out_state)) return true;
    return false;
  }

  /* BF1_NAV_MODE_HYBRID:
   * - Macro infantry objective movement -> Flow Field primary (async build, ~10us hit),
   *                                        budgeted HPA* fallback while building / indoors
   * - Micro-tactical / vehicle intents  -> Budgeted HPA* direct */
  if (intent == BF1_NAV_INTENT_MACRO_OBJECTIVE) {
    if (bf1_flow_nav_try_step(query, out_state)) {
      InterlockedIncrement(&g_hybrid_flow_served);
      return true;
    }
    if (hpa_try_with_budget(query, out_state)) {
      InterlockedIncrement(&g_hybrid_hpa_served);
      return true;
    }
    return false;
  }

  if (hpa_try_with_budget(query, out_state)) {
    InterlockedIncrement(&g_hybrid_hpa_served);
    return true;
  }
  return false;
}

static bool solve_grid_via_hpa(const Bf1NavGridView *gv,
                               int32_t start_node, int32_t goal_node,
                               Bf1NavIntent intent,
                               int32_t *out_nodes, int32_t cap, int32_t *out_len) {
  if (!gv || !out_nodes || cap <= 0 || !out_len) return false;
  HpaGridView hg;
  memset(&hg, 0, sizeof(hg));
  hg.origin_x    = gv->origin_x;
  hg.origin_z    = gv->origin_z;
  hg.cell_size   = gv->cell_size;
  hg.width       = gv->width;
  hg.height      = gv->height;
  hg.total_nodes = gv->width * gv->height * HPA_LAYERS;
  hg.node_y      = gv->node_y;
  hg.node_flags  = gv->node_flags;
  hg.walk_mask   = gv->walk_edge_mask;
  hg.climb_mask  = gv->climb_mask;
  hg.edge_block  = gv->edge_block_mask;

  HpaIndex *idx = (HpaIndex *)calloc(1, sizeof(HpaIndex));
  if (!idx) return false;

  bool ok = false;
  uint64_t hash = ((uint64_t)(uint32_t)gv->width << 32) | (uint32_t)gv->height;
  if (hpa_index_build(idx, &hg, hash)) {
    HpaScratch sc;
    if (hpa_scratch_init(&sc)) {
      int32_t *tmp = (int32_t *)malloc((size_t)HPA_MAX_PATH_NODES * sizeof(int32_t));
      if (tmp) {
        HpaQueryParams qp;
        memset(&qp, 0, sizeof(qp));
        qp.climb_penalty        = 8.0f;
        qp.vehicle_mode         = (intent == BF1_NAV_INTENT_VEHICLE);
        qp.enable_smoothing     = (!qp.vehicle_mode) && g_hpa_smoothing;
        qp.danger_weight        = (intent == BF1_NAV_INTENT_FLANK) ? 1.5f : 0.0f;
        qp.max_local_expansions = 12000;

        HpaQueryStats st;
        if (hpa_find_path(idx, &sc, start_node, &goal_node, 1, &qp, tmp, &st) &&
            st.smoothed_len > 0 && st.smoothed_len <= cap) {
          memcpy(out_nodes, tmp, (size_t)st.smoothed_len * sizeof(int32_t));
          *out_len = st.smoothed_len;
          ok = true;
        }
        free(tmp);
      }
      hpa_scratch_free(&sc);
    }
    hpa_index_free(idx);
  }
  free(idx);
  return ok;
}

bool bf1_nav_router_solve_point_to_point(const Bf1NavGridView *gv,
                                         int32_t start_node, int32_t goal_node,
                                         Bf1NavIntent intent,
                                         Bf1NavPathResult *out_result) {
  if (!gv || !out_result || !out_result->nodes || out_result->capacity <= 0) return false;
  out_result->length  = 0;
  out_result->backend = BF1_NAV_BACKEND_NONE;
  out_result->ok      = false;

  Bf1NavMode mode = bf1_nav_router_get_mode();
  bool prefer_flow = (mode == BF1_NAV_MODE_FLOWFIELD) ||
                     (mode == BF1_NAV_MODE_HYBRID && intent == BF1_NAV_INTENT_MACRO_OBJECTIVE);

  if (prefer_flow) {
    if (bf1_flow_nav_solve_grid(gv, start_node, goal_node,
                                out_result->nodes, out_result->capacity, &out_result->length)) {
      out_result->backend = BF1_NAV_BACKEND_FLOWFIELD;
      out_result->ok      = true;
      return true;
    }
  }

  if (solve_grid_via_hpa(gv, start_node, goal_node, intent,
                         out_result->nodes, out_result->capacity, &out_result->length)) {
    out_result->backend = BF1_NAV_BACKEND_HPA;
    out_result->ok      = true;
    return true;
  }
  return false;
}

void bf1_nav_router_add_danger(float wx, float wz, float amount) {
  bf1_hpa_nav_add_danger(wx, wz, amount);
}

void bf1_nav_router_decay_heatmaps(float danger_decay, float crowd_decay) {
  bf1_hpa_nav_decay_heatmaps(danger_decay, crowd_decay);
}

void bf1_nav_router_get_stats(Bf1NavRouterStats *out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  out->mode = bf1_nav_router_get_mode();
  bf1_flow_nav_get_stats(&out->flow);
  bf1_hpa_nav_get_stats(&out->hpa);
  out->hybrid_flow_served = (int32_t)InterlockedCompareExchange(&g_hybrid_flow_served, 0, 0);
  out->hybrid_hpa_served  = (int32_t)InterlockedCompareExchange(&g_hybrid_hpa_served, 0, 0);
}
