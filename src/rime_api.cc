//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 2011-08-09 GONG Chen <chen.sst@gmail.com>
//

#include "rime_api_impl.h"

#include <cstring>
#include <sstream>
#include <rime/common.h>
#include <rime/module.h>
#include <rime/setup.h>

using namespace rime;

RIME_DEPRECATED void RimeSetupLogging(const char* app_name) {
  SetupLogging(app_name);
}

#if RIME_BUILD_SHARED_LIBS
void rime_declare_module_dependencies() {}
#else
extern void rime_require_module_core();
extern void rime_require_module_dict();
extern void rime_require_module_gears();
extern void rime_require_module_levers();
// link to default modules explicitly when building static library.
void rime_declare_module_dependencies() {
  rime_require_module_core();
  rime_require_module_dict();
  rime_require_module_gears();
  rime_require_module_levers();
}
#endif

RIME_API Bool RimeRegisterModule(RimeModule* module) {
  if (!module || !module->module_name)
    return False;
  ModuleManager::instance().Register(module->module_name, module);
  return True;
}

RIME_API RimeModule* RimeFindModule(const char* module_name) {
  return ModuleManager::instance().Find(module_name);
}

static void copy_dir(char* dir, size_t buffer_size, const path& p) {
  string string_path = p.string();
  strncpy(dir, string_path.c_str(), buffer_size);
}

void RimeGetSharedDataDirSecure(char* dir, size_t buffer_size) {
  copy_dir(dir, buffer_size, Service::instance().deployer().shared_data_dir);
}

void RimeGetUserDataDirSecure(char* dir, size_t buffer_size) {
  copy_dir(dir, buffer_size, Service::instance().deployer().user_data_dir);
}

void RimeGetPrebuiltDataDirSecure(char* dir, size_t buffer_size) {
  copy_dir(dir, buffer_size, Service::instance().deployer().prebuilt_data_dir);
}

void RimeGetStagingDirSecure(char* dir, size_t buffer_size) {
  copy_dir(dir, buffer_size, Service::instance().deployer().staging_dir);
}

void RimeGetSyncDirSecure(char* dir, size_t buffer_size) {
  copy_dir(dir, buffer_size, Service::instance().deployer().sync_dir);
}

const char* RimeGetVersion() {
  return RIME_VERSION;
}
