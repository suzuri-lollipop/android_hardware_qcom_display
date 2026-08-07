/*
* Copyright (c) 2017, The Linux Foundation. All rights reserved.
*
* Redistribution and use in source and binary forms, with or without
* modification, are permitted provided that the following conditions are
* met:
*   * Redistributions of source code must retain the above copyright
*     notice, this list of conditions and the following disclaimer.
*   * Redistributions in binary form must reproduce the above
*     copyright notice, this list of conditions and the following
*     disclaimer in the documentation and/or other materials provided
*     with the distribution.
*   * Neither the name of The Linux Foundation nor the names of its
*     contributors may be used to endorse or promote products derived
*     from this software without specific prior written permission.
*
* THIS SOFTWARE IS PROVIDED "AS IS" AND ANY EXPRESS OR IMPLIED
* WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT
* ARE DISCLAIMED.  IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS
* BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
* CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
* SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR
* BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
* WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE
* OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN
* IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

#include <dlfcn.h>
#include <errno.h>

#include <utility>

#include "drm_lib_loader.h"

#define __CLASS__ "DRMLibLoader"

using std::mutex;
using std::lock_guard;

namespace drm_utils {

namespace {

// Sony's sdm845 libsdedrm blob predates the bit_clk_rate and vic additions to
// DRMModeInfo.  The blob advances the modes vector by 104 bytes per element;
// passing the current 120-byte type directly makes vector::size() appear huge.
struct LegacyDRMModeInfo {
  drmModeModeInfo mode;
  sde_drm::DRMTopology topology;
  int num_roi;
  int xstart;
  int ystart;
  int walign;
  int halign;
  int wmin;
  int hmin;
  bool roi_merge;
};

struct LegacyDRMConnectorInfo {
  uint32_t mmWidth;
  uint32_t mmHeight;
  uint32_t type;
  std::vector<LegacyDRMModeInfo> modes;
  std::string panel_name;
  sde_drm::DRMPanelMode panel_mode;
  bool is_primary;
  bool dynamic_fps;
  std::vector<std::pair<uint32_t, uint64_t>> formats_supported;
  uint32_t max_linewidth;
  sde_drm::DRMRotation panel_orientation;
  drm_panel_hdr_properties panel_hdr_prop;
  uint32_t transfer_time_us;
  drm_msm_ext_hdr_properties ext_hdr_prop;
  bool is_connected;
};

static_assert(sizeof(LegacyDRMModeInfo) == 104, "unexpected legacy DRM mode ABI");
static_assert(sizeof(void *) != 8 || sizeof(LegacyDRMConnectorInfo) == 184,
              "unexpected legacy DRM connector ABI");

}  // namespace

DRMLibLoader *DRMLibLoader::s_instance = nullptr;
mutex DRMLibLoader::s_lock;

DRMLibLoader *DRMLibLoader::GetInstance() {
  lock_guard<mutex> obj(s_lock);

  if (!s_instance) {
    s_instance = new DRMLibLoader();
  }

  return s_instance;
}

void DRMLibLoader::Destroy() {
  lock_guard<mutex> obj(s_lock);
  if (s_instance) {
    delete s_instance;
    s_instance = nullptr;
  }
}

int DRMLibLoader::GetConnectorInfo(sde_drm::DRMManagerInterface *drm_mgr_intf,
                                   uint32_t conn_id, sde_drm::DRMConnectorInfo *info) {
  if (!drm_mgr_intf || !info) {
    return -EINVAL;
  }

  LegacyDRMConnectorInfo legacy_info = {};
  int ret = drm_mgr_intf->GetConnectorInfo(
      conn_id, reinterpret_cast<sde_drm::DRMConnectorInfo *>(&legacy_info));
  if (ret) {
    return ret;
  }

  info->mmWidth = legacy_info.mmWidth;
  info->mmHeight = legacy_info.mmHeight;
  info->type = legacy_info.type;
  // SOV37: the legacy blob has no type_id; upstream CAF expects the first DSI connector
  // to carry 1 here, because HWPeripheralDRM derives the backlight sysfs path as
  // panel(type_id-1)-backlight and the kernel registers the primary panel as
  // panel0-backlight. A zero here produced panel-1-backlight and every
  // SetPanelBrightness call failed (backlight never dimmed/switched off on sleep).
  info->type_id = 1;
  info->modes.clear();
  info->modes.reserve(legacy_info.modes.size());
  for (const auto &legacy_mode : legacy_info.modes) {
    sde_drm::DRMModeInfo mode = {};
    mode.mode = legacy_mode.mode;
    mode.topology = legacy_mode.topology;
    mode.num_roi = legacy_mode.num_roi;
    mode.xstart = legacy_mode.xstart;
    mode.ystart = legacy_mode.ystart;
    mode.walign = legacy_mode.walign;
    mode.halign = legacy_mode.halign;
    mode.wmin = legacy_mode.wmin;
    mode.hmin = legacy_mode.hmin;
    mode.roi_merge = legacy_mode.roi_merge;
    mode.bit_clk_rate = 0;
    mode.vic = 0;
    info->modes.push_back(mode);
  }

  info->panel_name = std::move(legacy_info.panel_name);
  info->panel_mode = legacy_info.panel_mode;
  info->is_primary = legacy_info.is_primary;
  info->dynamic_fps = legacy_info.dynamic_fps;
  info->formats_supported = std::move(legacy_info.formats_supported);
  info->max_linewidth = legacy_info.max_linewidth;
  info->panel_orientation = legacy_info.panel_orientation;
  info->panel_hdr_prop = legacy_info.panel_hdr_prop;
  info->transfer_time_us = legacy_info.transfer_time_us;
  info->ext_hdr_prop = legacy_info.ext_hdr_prop;
  info->is_connected = legacy_info.is_connected;
  info->dyn_bitclk_support = false;
  info->edid.clear();
  info->is_wb_ubwc_supported = false;

  return 0;
}

DRMLibLoader::DRMLibLoader() {
  if (Open("libsdedrm.so")) {
    if (Sym("GetDRMManager", reinterpret_cast<void **>(&func_get_drm_manager_)) &&
        Sym("DestroyDRMManager", reinterpret_cast<void **>(&func_destroy_drm_manager_))) {
      is_loaded_ = true;
    }
  }
}

DRMLibLoader::~DRMLibLoader() {
  if (lib_) {
    ::dlclose(lib_);
    lib_ = nullptr;
  }
}

bool DRMLibLoader::Open(const char *lib_name) {
  lib_ = ::dlopen(lib_name, RTLD_NOW);

  return (lib_ != nullptr);
}

bool DRMLibLoader::Sym(const char *func_name, void **func_ptr) {
  if (lib_) {
    *func_ptr = ::dlsym(lib_, func_name);
  }

  return (*func_ptr != nullptr);
}

}  // namespace drm_utils
