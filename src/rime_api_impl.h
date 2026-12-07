// intended to be included multiple times in c++ source files with different
// RIME_FLAVORED macro definitions

#include "rime_api.h"

#include <rime/common.h>
#include <rime/composition.h>
#include <rime/config.h>
#include <rime/context.h>
#include <rime/deployer.h>
#include <rime/key_event.h>
#include <rime/menu.h>
#include <rime/module.h>
#include <rime/registry.h>
#include <rime/schema.h>
#include <rime/service.h>
#include <rime/setup.h>
#include <rime/signature.h>
#include <rime/switches.h>

using namespace rime;

void rime_declare_module_dependencies();

static Deployer& rime_deployer() {
  return Service::instance().deployer();
}

static char* rime_dup_str(const string& s) {
  char* out = new char[s.length() + 1];
  std::strcpy(out, s.c_str());
  return out;
}

static char* rime_dup_nonempty(const string& s) {
  return s.empty() ? nullptr : rime_dup_str(s);
}

template <class R, class F>
static R with_context(RimeSessionId session_id, R fallback, F&& fn) {
  an<Session> session(Service::instance().GetSession(session_id));
  Context* ctx = session ? session->context() : nullptr;
  return ctx ? fn(session.get(), ctx) : fallback;
}

template <class F>
static void with_context_void(RimeSessionId session_id, F&& fn) {
  if (an<Session> session = Service::instance().GetSession(session_id)) {
    if (Context* ctx = session->context())
      fn(session.get(), ctx);
  }
}

static Config* as_config(RimeConfig* config, const char* key = "") {
  return (config && key) ? reinterpret_cast<Config*>(config->ptr) : nullptr;
}

RIME_DEPRECATED void RimeSetup(RimeTraits* traits) {
  rime_declare_module_dependencies();

  SetupDeployer(traits);
  if (RIME_PROVIDED(traits, app_name)) {
    if (RIME_STRUCT_HAS_MEMBER(*traits, traits->min_log_level) &&
        RIME_STRUCT_HAS_MEMBER(*traits, traits->log_dir)) {
      SetupLogging(traits->app_name, traits->min_log_level, traits->log_dir);
    } else {
      SetupLogging(traits->app_name);
    }
  }
}

RIME_DEPRECATED void RimeSetNotificationHandler(RimeNotificationHandler handler,
                                                void* context_object) {
  if (handler) {
    Service::instance().SetNotificationHandler(
        [context_object, handler](auto id, auto type, auto value) {
          handler(context_object, id, type, value);
        });
  } else {
    Service::instance().ClearNotificationHandler();
  }
}

RIME_DEPRECATED void RimeInitialize(RimeTraits* traits) {
  SetupDeployer(traits);
  LoadModules(RIME_PROVIDED(traits, modules) ? traits->modules
                                             : kDefaultModules);
  Service::instance().StartService();
}

RIME_DEPRECATED void RimeFinalize() {
  rime_deployer().JoinMaintenanceThread();
  Service::instance().StopService();
  Registry::instance().Clear();
  ModuleManager::instance().UnloadModules();
}

RIME_DEPRECATED Bool RimeStartMaintenance(Bool full_check) {
  LoadModules(kDeployerModules);
  Deployer& deployer(rime_deployer());
  deployer.RunTask("clean_old_log_files");
  if (!deployer.RunTask("installation_update")) {
    return False;
  }
  if (!full_check) {
    TaskInitializer args{
        vector<path>{
            deployer.user_data_dir,
            deployer.shared_data_dir,
        },
    };
    if (!deployer.RunTask("detect_modifications", args)) {
      return False;
    }
    LOG(INFO) << "changes detected; starting maintenance.";
  }
  deployer.ScheduleTask("workspace_update");
  deployer.ScheduleTask("user_dict_upgrade");
  deployer.ScheduleTask("cleanup_trash");
  deployer.StartMaintenance();
  return True;
}

RIME_DEPRECATED Bool RimeStartMaintenanceOnWorkspaceChange() {
  return RimeStartMaintenance(False);
}

RIME_DEPRECATED Bool RimeIsMaintenancing() {
  return Bool(rime_deployer().IsMaintenanceMode());
}

RIME_DEPRECATED void RimeJoinMaintenanceThread() {
  rime_deployer().JoinMaintenanceThread();
}

// deployment

RIME_DEPRECATED void RimeDeployerInitialize(RimeTraits* traits) {
  SetupDeployer(traits);
  LoadModules(RIME_PROVIDED(traits, modules) ? traits->modules
                                             : kDeployerModules);
}

RIME_DEPRECATED Bool RimePrebuildAllSchemas() {
  return Bool(rime_deployer().RunTask("prebuild_all_schemas"));
}

RIME_DEPRECATED Bool RimeDeployWorkspace() {
  Deployer& deployer(rime_deployer());
  return Bool(deployer.RunTask("installation_update") &&
              deployer.RunTask("workspace_update") &&
              deployer.RunTask("user_dict_upgrade") &&
              deployer.RunTask("cleanup_trash"));
}

RIME_DEPRECATED Bool RimeDeploySchema(const char* schema_file) {
  return Bool(rime_deployer().RunTask("schema_update", path(schema_file)));
}

RIME_DEPRECATED Bool RimeDeployConfigFile(const char* file_name,
                                          const char* version_key) {
  TaskInitializer args(make_pair<string, string>(file_name, version_key));
  return Bool(rime_deployer().RunTask("config_file_update", args));
}

RIME_DEPRECATED Bool RimeSyncUserData() {
  Service::instance().CleanupAllSessions();
  Deployer& deployer(rime_deployer());
  deployer.ScheduleTask("installation_update");
  deployer.ScheduleTask("backup_config_files");
  deployer.ScheduleTask("user_dict_sync");
  return Bool(deployer.StartMaintenance());
}

// session management

RIME_DEPRECATED RimeSessionId RimeCreateSession() {
  return Service::instance().CreateSession();
}

RIME_DEPRECATED Bool RimeFindSession(RimeSessionId session_id) {
  return Bool(session_id && Service::instance().GetSession(session_id));
}

RIME_DEPRECATED Bool RimeDestroySession(RimeSessionId session_id) {
  return Bool(Service::instance().DestroySession(session_id));
}

RIME_DEPRECATED void RimeCleanupStaleSessions() {
  Service::instance().CleanupStaleSessions();
}

RIME_DEPRECATED void RimeCleanupAllSessions() {
  Service::instance().CleanupAllSessions();
}

// input

RIME_DEPRECATED Bool RimeProcessKey(RimeSessionId session_id,
                                    int keycode,
                                    int mask) {
  auto session = Service::instance().GetSession(session_id);
  return session ? Bool(session->ProcessKey(KeyEvent(keycode, mask))) : False;
}

RIME_DEPRECATED Bool RimeCommitComposition(RimeSessionId session_id) {
  auto session = Service::instance().GetSession(session_id);
  return session ? Bool(session->CommitComposition()) : False;
}

RIME_DEPRECATED void RimeClearComposition(RimeSessionId session_id) {
  if (auto session = Service::instance().GetSession(session_id))
    session->ClearComposition();
}

// output

static void rime_candidate_copy(RimeCandidate* dest, const an<Candidate>& src) {
  dest->text = rime_dup_str(src->text());
  dest->comment = rime_dup_nonempty(src->comment());
  dest->reserved = nullptr;
}

RIME_DEPRECATED Bool RimeGetContext(RimeSessionId session_id,
                                    RIME_FLAVORED(RimeContext) * context) {
  if (!context || context->data_size <= 0)
    return False;
  RIME_STRUCT_CLEAR(*context);
  return with_context(session_id, False, [&](Session* session, Context* ctx) {
    if (ctx->IsComposing()) {
      Preedit preedit = ctx->GetPreedit();
      context->composition.length = preedit.text.length();
      context->composition.preedit = rime_dup_str(preedit.text);
      context->composition.cursor_pos = preedit.caret_pos;
      context->composition.sel_start = preedit.sel_start;
      context->composition.sel_end = preedit.sel_end;
      if (RIME_STRUCT_HAS_MEMBER(*context, context->commit_text_preview)) {
        context->commit_text_preview =
            rime_dup_nonempty(ctx->GetCommitTextPreview());
      }
    }
    if (ctx->HasMenu()) {
      Segment& seg(ctx->composition().back());
      Schema* schema = session->schema();
      int page_size = schema ? schema->page_size() : 5;
      int selected_index = seg.selected_index;
      int page_no = selected_index / page_size;
      if (the<Page> page{seg.menu->CreatePage(page_size, page_no)}) {
        context->menu.page_size = page_size;
        context->menu.page_no = page_no;
        context->menu.is_last_page = Bool(page->is_last_page);
        context->menu.highlighted_candidate_index = selected_index % page_size;
        context->menu.num_candidates = page->candidates.size();
        if (ctx->get_option("_hide_candidate")) {
          context->menu.num_candidates = 0;
          return True;
        }
        context->menu.candidates = new RimeCandidate[page->candidates.size()];
        int i = 0;
        for (const an<Candidate>& cand : page->candidates)
          rime_candidate_copy(&context->menu.candidates[i++], cand);
        if (schema) {
          context->menu.select_keys = rime_dup_nonempty(schema->select_keys());
          an<ConfigList> select_labels =
              schema->config()->GetList("menu/alternative_select_labels");
          if (select_labels && (size_t)page_size <= select_labels->size()) {
            context->select_labels = new char*[page_size];
            for (size_t j = 0; j < (size_t)page_size; ++j)
              context->select_labels[j] =
                  rime_dup_str(select_labels->GetValueAt(j)->str());
          }
        }
      }
    }
    return True;
  });
}

RIME_DEPRECATED Bool RimeFreeContext(RIME_FLAVORED(RimeContext) * context) {
  if (!context || context->data_size <= 0)
    return False;
  delete[] context->composition.preedit;
  for (int i = 0; i < context->menu.num_candidates; ++i) {
    delete[] context->menu.candidates[i].text;
    delete[] context->menu.candidates[i].comment;
  }
  delete[] context->menu.candidates;
  delete[] context->menu.select_keys;
  if (RIME_STRUCT_HAS_MEMBER(*context, context->select_labels) &&
      context->select_labels) {
    for (int i = 0; i < context->menu.page_size; ++i) {
      delete[] context->select_labels[i];
    }
    delete[] context->select_labels;
  }
  if (RIME_STRUCT_HAS_MEMBER(*context, context->commit_text_preview)) {
    delete[] context->commit_text_preview;
  }
  RIME_STRUCT_CLEAR(*context);
  return True;
}

RIME_DEPRECATED Bool RimeGetCommit(RimeSessionId session_id,
                                   RimeCommit* commit) {
  if (!commit)
    return False;
  RIME_STRUCT_CLEAR(*commit);
  auto session = Service::instance().GetSession(session_id);
  if (!session || session->commit_text().empty())
    return False;
  commit->text = rime_dup_str(session->commit_text());
  session->ResetCommitText();
  return True;
}

RIME_DEPRECATED Bool RimeFreeCommit(RimeCommit* commit) {
  if (!commit)
    return False;
  delete[] commit->text;
  RIME_STRUCT_CLEAR(*commit);
  return True;
}

RIME_DEPRECATED Bool RimeGetStatus(RimeSessionId session_id,
                                   RIME_FLAVORED(RimeStatus) * status) {
  if (!status || status->data_size <= 0)
    return False;
  RIME_STRUCT_CLEAR(*status);
  return with_context(session_id, False, [&](Session* session, Context* ctx) {
    Schema* schema = session->schema();
    if (!schema)
      return False;
    status->schema_id = rime_dup_str(schema->schema_id());
    status->schema_name = rime_dup_str(schema->schema_name());
    status->is_disabled = Bool(Service::instance().disabled());
    status->is_composing = Bool(ctx->IsComposing());
    status->is_ascii_mode = Bool(ctx->get_option("ascii_mode"));
    status->is_full_shape = Bool(ctx->get_option("full_shape"));
    status->is_simplified = Bool(ctx->get_option("simplification"));
    status->is_traditional = Bool(ctx->get_option("traditional"));
    status->is_ascii_punct = Bool(ctx->get_option("ascii_punct"));
    return True;
  });
}

RIME_DEPRECATED Bool RimeFreeStatus(RIME_FLAVORED(RimeStatus) * status) {
  if (!status || status->data_size <= 0)
    return False;
  delete[] status->schema_id;
  delete[] status->schema_name;
  RIME_STRUCT_CLEAR(*status);
  return True;
}

// accessing candidate list

RIME_DEPRECATED Bool
RimeCandidateListFromIndex(RimeSessionId session_id,
                           RimeCandidateListIterator* iterator,
                           int index) {
  if (!iterator)
    return False;
  return with_context(session_id, False, [&](Session*, Context* ctx) {
    if (!ctx->HasMenu())
      return False;
    memset(iterator, 0, sizeof(RimeCandidateListIterator));
    iterator->ptr = ctx->composition().back().menu.get();
    iterator->index = index - 1;
    return True;
  });
}

RIME_DEPRECATED Bool
RimeCandidateListBegin(RimeSessionId session_id,
                       RimeCandidateListIterator* iterator) {
  return RimeCandidateListFromIndex(session_id, iterator, 0);
}

RIME_DEPRECATED Bool
RimeCandidateListNext(RimeCandidateListIterator* iterator) {
  Menu* menu = iterator ? reinterpret_cast<Menu*>(iterator->ptr) : nullptr;
  if (!menu)
    return False;
  ++iterator->index;
  if (auto cand = menu->GetCandidateAt((size_t)iterator->index)) {
    delete[] iterator->candidate.text;
    delete[] iterator->candidate.comment;
    rime_candidate_copy(&iterator->candidate, cand);
    return True;
  }
  return False;
}

RIME_DEPRECATED void RimeCandidateListEnd(RimeCandidateListIterator* iterator) {
  if (!iterator)
    return;
  delete[] iterator->candidate.text;
  delete[] iterator->candidate.comment;
  memset(iterator, 0, sizeof(RimeCandidateListIterator));
}

// runtime options

RIME_DEPRECATED void RimeSetOption(RimeSessionId session_id,
                                   const char* option,
                                   Bool value) {
  with_context_void(session_id,
                    [&](Session*, Context* ctx) { ctx->set_option(option, !!value); });
}

RIME_DEPRECATED Bool RimeGetOption(RimeSessionId session_id,
                                   const char* option) {
  return with_context(session_id, False, [&](Session*, Context* ctx) {
    return Bool(ctx->get_option(option));
  });
}

RIME_DEPRECATED void RimeSetProperty(RimeSessionId session_id,
                                     const char* prop,
                                     const char* value) {
  with_context_void(
      session_id, [&](Session*, Context* ctx) { ctx->set_property(prop, value); });
}

RIME_DEPRECATED Bool RimeGetProperty(RimeSessionId session_id,
                                     const char* prop,
                                     char* value,
                                     size_t buffer_size) {
  return with_context(session_id, False, [&](Session*, Context* ctx) {
    string str_value(ctx->get_property(prop));
    if (str_value.empty())
      return False;
    strncpy(value, str_value.c_str(), buffer_size);
    return True;
  });
}

RIME_DEPRECATED Bool RimeGetSchemaList(RimeSchemaList* output) {
  if (!output)
    return False;
  output->size = 0;
  output->list = NULL;
  Schema default_schema;
  Config* config = default_schema.config();
  an<ConfigList> schema_list = config ? config->GetList("schema_list") : nullptr;
  if (!schema_list || schema_list->size() == 0)
    return False;
  output->list = new RimeSchemaListItem[schema_list->size()];
  for (size_t i = 0; i < schema_list->size(); ++i) {
    an<ConfigMap> item = As<ConfigMap>(schema_list->GetAt(i));
    an<ConfigValue> schema_property = item ? item->GetValue("schema") : nullptr;
    if (!schema_property)
      continue;
    const string& schema_id(schema_property->str());
    RimeSchemaListItem& x(output->list[output->size++]);
    x.schema_id = rime_dup_str(schema_id);
    x.name = rime_dup_str(Schema(schema_id).schema_name());
    x.reserved = NULL;
  }
  if (output->size == 0) {
    delete[] output->list;
    output->list = NULL;
    return False;
  }
  return True;
}

RIME_DEPRECATED void RimeFreeSchemaList(RimeSchemaList* schema_list) {
  if (!schema_list)
    return;
  if (schema_list->list) {
    for (size_t i = 0; i < schema_list->size; ++i) {
      delete[] schema_list->list[i].schema_id;
      delete[] schema_list->list[i].name;
    }
    delete[] schema_list->list;
  }
  schema_list->size = 0;
  schema_list->list = NULL;
}

RIME_DEPRECATED Bool RimeGetCurrentSchema(RimeSessionId session_id,
                                          char* schema_id,
                                          size_t buffer_size) {
  auto session = Service::instance().GetSession(session_id);
  Schema* schema = session ? session->schema() : nullptr;
  if (!schema)
    return False;
  strncpy(schema_id, schema->schema_id().c_str(), buffer_size);
  return True;
}

RIME_DEPRECATED Bool RimeSelectSchema(RimeSessionId session_id,
                                      const char* schema_id) {
  auto session = schema_id ? Service::instance().GetSession(session_id) : nullptr;
  if (!session)
    return False;
  session->ApplySchema(new Schema(schema_id));
  return True;
}

// config

static Bool open_config_in_component(const char* config_component,
                                     const char* config_id,
                                     RimeConfig* config) {
  if (!config_id || !config)
    return False;
  Config::Component* cc = Config::Require(config_component);
  Config* c = cc ? cc->Create(config_id) : nullptr;
  if (!c)
    return False;
  config->ptr = (void*)c;
  return True;
}

RIME_DEPRECATED Bool RimeSchemaOpen(const char* schema_id, RimeConfig* config) {
  return open_config_in_component("schema", schema_id, config);
}

RIME_DEPRECATED Bool RimeConfigOpen(const char* config_id, RimeConfig* config) {
  return open_config_in_component("config", config_id, config);
}

RIME_DEPRECATED Bool RimeUserConfigOpen(const char* config_id,
                                        RimeConfig* config) {
  return open_config_in_component("user_config", config_id, config);
}

RIME_DEPRECATED Bool RimeConfigClose(RimeConfig* config) {
  Config* c = as_config(config);
  if (!c)
    return False;
  delete c;
  config->ptr = NULL;
  return True;
}

RIME_DEPRECATED Bool RimeConfigGetBool(RimeConfig* config,
                                       const char* key,
                                       Bool* value) {
  Config* c = as_config(config, key);
  bool bool_value = false;
  if (!c || !value || !c->GetBool(key, &bool_value))
    return False;
  *value = Bool(bool_value);
  return True;
}

RIME_DEPRECATED Bool RimeConfigGetInt(RimeConfig* config,
                                      const char* key,
                                      int* value) {
  Config* c = as_config(config, key);
  return (c && value) ? Bool(c->GetInt(key, value)) : False;
}

RIME_DEPRECATED Bool RimeConfigGetDouble(RimeConfig* config,
                                         const char* key,
                                         double* value) {
  Config* c = as_config(config, key);
  return (c && value) ? Bool(c->GetDouble(key, value)) : False;
}

RIME_DEPRECATED Bool RimeConfigGetString(RimeConfig* config,
                                         const char* key,
                                         char* value,
                                         size_t buffer_size) {
  Config* c = as_config(config, key);
  string str_value;
  if (!c || !value || !c->GetString(key, &str_value))
    return False;
  std::strncpy(value, str_value.c_str(), buffer_size);
  return True;
}

RIME_DEPRECATED const char* RimeConfigGetCString(RimeConfig* config,
                                                 const char* key) {
  Config* c = as_config(config, key);
  an<ConfigValue> v = c ? c->GetValue(key) : nullptr;
  return v ? v->str().c_str() : NULL;
}

RIME_DEPRECATED Bool RimeConfigUpdateSignature(RimeConfig* config,
                                               const char* signer) {
  Config* c = as_config(config, signer);
  return c ? Bool(Signature(signer).Sign(c, &rime_deployer())) : False;
}

template <class T>
struct RimeConfigIteratorImpl {
  typename T::Iterator iter;
  typename T::Iterator end;
  string prefix;
  string key;
  string path;
  RimeConfigIteratorImpl<T>(T& container, const string& root_path)
      : iter(container.begin()), end(container.end()) {
    if (!root_path.empty() && root_path != "/")
      prefix = root_path + "/";
  }
};

template <class T, class Getter>
static Bool config_begin_iter(RimeConfigIterator* iterator,
                              RimeConfig* config,
                              const char* key,
                              void* RimeConfigIterator::*slot,
                              Getter getter) {
  if (!iterator || !config || !key)
    return False;
  memset(iterator, 0, sizeof(RimeConfigIterator));
  iterator->index = -1;
  Config* c = as_config(config, key);
  an<T> container = c ? getter(c, key) : nullptr;
  if (!container)
    return False;
  iterator->*slot = new RimeConfigIteratorImpl<T>(*container, key);
  return True;
}

template <class T, class KeyFn>
static Bool config_next_iter(RimeConfigIterator* iterator,
                             void* slot,
                             KeyFn key_fn) {
  auto* p = reinterpret_cast<RimeConfigIteratorImpl<T>*>(slot);
  if (!p)
    return False;
  if (++iterator->index > 0)
    ++p->iter;
  if (p->iter == p->end)
    return False;
  p->key = key_fn(iterator->index, p->iter);
  p->path = p->prefix + p->key;
  iterator->key = p->key.c_str();
  iterator->path = p->path.c_str();
  return True;
}

RIME_DEPRECATED Bool RimeConfigBeginList(RimeConfigIterator* iterator,
                                         RimeConfig* config,
                                         const char* key) {
  return config_begin_iter<ConfigList>(
      iterator, config, key, &RimeConfigIterator::list,
      [](Config* c, const char* k) { return c->GetList(k); });
}

RIME_DEPRECATED Bool RimeConfigBeginMap(RimeConfigIterator* iterator,
                                        RimeConfig* config,
                                        const char* key) {
  return config_begin_iter<ConfigMap>(
      iterator, config, key, &RimeConfigIterator::map,
      [](Config* c, const char* k) { return c->GetMap(k); });
}

RIME_DEPRECATED Bool RimeConfigNext(RimeConfigIterator* iterator) {
  if (iterator->list) {
    return config_next_iter<ConfigList>(
        iterator, iterator->list,
        [](int idx, ConfigList::Iterator&) { return "@" + std::to_string(idx); });
  }
  if (iterator->map) {
    return config_next_iter<ConfigMap>(
        iterator, iterator->map,
        [](int, ConfigMap::Iterator& it) { return it->first; });
  }
  return False;
}

RIME_DEPRECATED void RimeConfigEnd(RimeConfigIterator* iterator) {
  if (!iterator)
    return;
  delete reinterpret_cast<RimeConfigIteratorImpl<ConfigList>*>(iterator->list);
  delete reinterpret_cast<RimeConfigIteratorImpl<ConfigMap>*>(iterator->map);
  memset(iterator, 0, sizeof(RimeConfigIterator));
}

RIME_DEPRECATED Bool RimeSimulateKeySequence(RimeSessionId session_id,
                                             const char* key_sequence) {
  LOG(INFO) << "simulate key sequence: " << key_sequence;
  auto session = Service::instance().GetSession(session_id);
  if (!session)
    return False;
  KeySequence keys;
  if (!keys.Parse(key_sequence)) {
    LOG(ERROR) << "error parsing input: '" << key_sequence << "'";
    return False;
  }
  for (const KeyEvent& key : keys)
    session->ProcessKey(key);
  return True;
}

RIME_DEPRECATED Bool RimeRunTask(const char* task_name) {
  return task_name ? Bool(rime_deployer().RunTask(task_name)) : False;
}

template <path Deployer::*Dir>
static const char* get_deployer_dir() {
  static string string_path;
  string_path = (rime_deployer().*Dir).string();
  return string_path.c_str();
}

RIME_DEPRECATED const char* RimeGetSharedDataDir() {
  return get_deployer_dir<&Deployer::shared_data_dir>();
}

RIME_DEPRECATED const char* RimeGetUserDataDir() {
  return get_deployer_dir<&Deployer::user_data_dir>();
}

RIME_DEPRECATED const char* RimeGetPrebuiltDataDir() {
  return get_deployer_dir<&Deployer::prebuilt_data_dir>();
}

RIME_DEPRECATED const char* RimeGetStagingDir() {
  return get_deployer_dir<&Deployer::staging_dir>();
}

RIME_DEPRECATED const char* RimeGetSyncDir() {
  return get_deployer_dir<&Deployer::sync_dir>();
}

RIME_DEPRECATED const char* RimeGetUserId() {
  return rime_deployer().user_id.c_str();
}

RIME_DEPRECATED void RimeGetUserDataSyncDir(char* dir, size_t buffer_size) {
  string string_path = rime_deployer().user_data_sync_dir().string();
  strncpy(dir, string_path.c_str(), buffer_size);
}

RIME_DEPRECATED Bool RimeConfigInit(RimeConfig* config) {
  if (!config || config->ptr)
    return False;
  config->ptr = (void*)new Config;
  return True;
}

RIME_DEPRECATED Bool RimeConfigLoadString(RimeConfig* config,
                                          const char* yaml) {
  if (!config || !yaml)
    return False;
  if (!config->ptr)
    RimeConfigInit(config);
  std::istringstream iss(yaml);
  return Bool(reinterpret_cast<Config*>(config->ptr)->LoadFromStream(iss));
}

RIME_DEPRECATED Bool RimeConfigGetItem(RimeConfig* config,
                                       const char* key,
                                       RimeConfig* value) {
  Config* c = as_config(config, key);
  if (!c || !value)
    return False;
  if (!value->ptr)
    RimeConfigInit(value);
  *reinterpret_cast<Config*>(value->ptr) = c->GetItem(key);
  return True;
}

RIME_DEPRECATED Bool RimeConfigSetItem(RimeConfig* config,
                                       const char* key,
                                       RimeConfig* value) {
  Config* c = as_config(config, key);
  if (!c)
    return False;
  Config* v = as_config(value);
  return Bool(c->SetItem(key, v ? v->GetItem("") : an<ConfigItem>()));
}

RIME_DEPRECATED Bool RimeConfigSetBool(RimeConfig* config,
                                       const char* key,
                                       Bool value) {
  Config* c = as_config(config, key);
  return c ? Bool(c->SetBool(key, value != False)) : False;
}

RIME_DEPRECATED Bool RimeConfigSetInt(RimeConfig* config,
                                      const char* key,
                                      int value) {
  Config* c = as_config(config, key);
  return c ? Bool(c->SetInt(key, value)) : False;
}

RIME_DEPRECATED Bool RimeConfigSetDouble(RimeConfig* config,
                                         const char* key,
                                         double value) {
  Config* c = as_config(config, key);
  return c ? Bool(c->SetDouble(key, value)) : False;
}

RIME_DEPRECATED Bool RimeConfigSetString(RimeConfig* config,
                                         const char* key,
                                         const char* value) {
  Config* c = as_config(config, key);
  return (c && value) ? Bool(c->SetString(key, value)) : False;
}

RIME_DEPRECATED Bool RimeConfigClear(RimeConfig* config, const char* key) {
  Config* c = as_config(config, key);
  return c ? Bool(c->SetItem(key, nullptr)) : False;
}

RIME_DEPRECATED Bool RimeConfigCreateList(RimeConfig* config, const char* key) {
  Config* c = as_config(config, key);
  return c ? Bool(c->SetItem(key, New<ConfigList>())) : False;
}

RIME_DEPRECATED Bool RimeConfigCreateMap(RimeConfig* config, const char* key) {
  Config* c = as_config(config, key);
  return c ? Bool(c->SetItem(key, New<ConfigMap>())) : False;
}

RIME_DEPRECATED size_t RimeConfigListSize(RimeConfig* config, const char* key) {
  Config* c = as_config(config, key);
  an<ConfigList> list = c ? c->GetList(key) : nullptr;
  return list ? list->size() : 0;
}

static bool do_with_candidate(RimeSessionId session_id,
                              size_t index,
                              bool (Context::*verb)(size_t index)) {
  return with_context(session_id, false,
                      [&](Session*, Context* ctx) { return (ctx->*verb)(index); });
}

static bool do_with_candidate_on_current_page(
    RimeSessionId session_id,
    size_t index,
    bool (Context::*verb)(size_t index)) {
  return with_context(session_id, false, [&](Session* session, Context* ctx) {
    Schema* schema = ctx->HasMenu() ? session->schema() : nullptr;
    if (!schema)
      return false;
    size_t page_size = (size_t)schema->page_size();
    if (index >= page_size)
      return false;
    size_t page_start =
        ctx->composition().back().selected_index / page_size * page_size;
    return (ctx->*verb)(page_start + index);
  });
}

static Bool RimeChangePage(RimeSessionId session_id, Bool backward) {
  return with_context(session_id, False, [&](Session* session, Context* ctx) {
    Schema* schema = ctx->HasMenu() ? session->schema() : nullptr;
    if (!schema)
      return False;
    size_t page_size = (size_t)schema->page_size();
    auto& seg(ctx->composition().back());
    size_t current_index = seg.selected_index;
    size_t index =
        backward ? (current_index <= page_size ? 0 : current_index - page_size)
                 : (current_index + page_size);
    seg.tags.insert("paging");
    return Bool(ctx->Highlight(index));
  });
}

static Bool RimeHighlightCandidate(RimeSessionId session_id, size_t index) {
  return (Bool)do_with_candidate(session_id, index, &Context::Highlight);
}

static Bool RimeHighlightCandidateOnCurrentPage(RimeSessionId session_id,
                                                size_t index) {
  return (Bool)do_with_candidate_on_current_page(session_id, index,
                                                 &Context::Highlight);
}

RIME_DEPRECATED Bool RimeSelectCandidate(RimeSessionId session_id,
                                         size_t index) {
  return (Bool)do_with_candidate(session_id, index, &Context::Select);
}

RIME_DEPRECATED Bool RimeSelectCandidateOnCurrentPage(RimeSessionId session_id,
                                                      size_t index) {
  return (Bool)do_with_candidate_on_current_page(session_id, index,
                                                 &Context::Select);
}

RIME_DEPRECATED Bool RimeDeleteCandidate(RimeSessionId session_id,
                                         size_t index) {
  return (Bool)do_with_candidate(session_id, index, &Context::DeleteCandidate);
}

RIME_DEPRECATED Bool RimeDeleteCandidateOnCurrentPage(RimeSessionId session_id,
                                                      size_t index) {
  return (Bool)do_with_candidate_on_current_page(session_id, index,
                                                 &Context::DeleteCandidate);
}

static const char* RimeGetInput(RimeSessionId session_id) {
  return with_context(session_id, (const char*)NULL,
                      [](Session*, Context* ctx) { return ctx->input().c_str(); });
}

RIME_DEPRECATED Bool RimeSetInput(RimeSessionId session_id, const char* input) {
  return with_context(session_id, False, [&](Session*, Context* ctx) {
    ctx->set_input(input);
    return True;
  });
}

static size_t RimeGetCaretPos(RimeSessionId session_id) {
  return with_context(session_id, (size_t)0,
                      [](Session*, Context* ctx) { return ctx->caret_pos(); });
}

static void RimeSetCaretPos(RimeSessionId session_id, size_t caret_pos) {
  with_context_void(session_id, [&](Session*, Context* ctx) {
    ctx->set_caret_pos(caret_pos);
  });
}

static RimeStringSlice RimeGetStateLabelAbbreviated(RimeSessionId session_id,
                                                    const char* option_name,
                                                    Bool state,
                                                    Bool abbreviated) {
  auto session = Service::instance().GetSession(session_id);
  Config* config = session ? session->schema()->config() : nullptr;
  if (!config)
    return {nullptr, 0};
  StringSlice label =
      Switches(config).GetStateLabel(option_name, state, abbreviated);
  return {label.str, label.length};
}

static const char* RimeGetStateLabel(RimeSessionId session_id,
                                     const char* option_name,
                                     Bool state) {
  return RimeGetStateLabelAbbreviated(session_id, option_name, state, False)
      .str;
}

void RimeGetSharedDataDirSecure(char* dir, size_t buffer_size);
void RimeGetUserDataDirSecure(char* dir, size_t buffer_size);
void RimeGetPrebuiltDataDirSecure(char* dir, size_t buffer_size);
void RimeGetStagingDirSecure(char* dir, size_t buffer_size);
void RimeGetSyncDirSecure(char* dir, size_t buffer_size);
const char* RimeGetVersion();

RIME_API RIME_FLAVORED(RimeApi) * RIME_FLAVORED(rime_get_api)() {
  static RIME_FLAVORED(RimeApi) s_api = {0};
  if (!s_api.data_size) {
    RIME_STRUCT_INIT(RIME_FLAVORED(RimeApi), s_api);
    s_api.setup = &RimeSetup;
    s_api.set_notification_handler = &RimeSetNotificationHandler;
    s_api.initialize = &RimeInitialize;
    s_api.finalize = &RimeFinalize;
    s_api.start_maintenance = &RimeStartMaintenance;
    s_api.is_maintenance_mode = &RimeIsMaintenancing;
    s_api.join_maintenance_thread = &RimeJoinMaintenanceThread;
    s_api.deployer_initialize = &RimeDeployerInitialize;
    s_api.prebuild = &RimePrebuildAllSchemas;
    s_api.deploy = &RimeDeployWorkspace;
    s_api.deploy_schema = &RimeDeploySchema;
    s_api.deploy_config_file = &RimeDeployConfigFile;
    s_api.sync_user_data = &RimeSyncUserData;
    s_api.create_session = &RimeCreateSession;
    s_api.find_session = &RimeFindSession;
    s_api.destroy_session = &RimeDestroySession;
    s_api.cleanup_stale_sessions = &RimeCleanupStaleSessions;
    s_api.cleanup_all_sessions = &RimeCleanupAllSessions;
    s_api.process_key = &RimeProcessKey;
    s_api.commit_composition = &RimeCommitComposition;
    s_api.clear_composition = &RimeClearComposition;
    s_api.get_commit = &RimeGetCommit;
    s_api.free_commit = &RimeFreeCommit;
    s_api.get_context = &RimeGetContext;
    s_api.free_context = &RimeFreeContext;
    s_api.get_status = &RimeGetStatus;
    s_api.free_status = &RimeFreeStatus;
    s_api.set_option = &RimeSetOption;
    s_api.get_option = &RimeGetOption;
    s_api.set_property = &RimeSetProperty;
    s_api.get_property = &RimeGetProperty;
    s_api.get_schema_list = &RimeGetSchemaList;
    s_api.free_schema_list = &RimeFreeSchemaList;
    s_api.get_current_schema = &RimeGetCurrentSchema;
    s_api.select_schema = &RimeSelectSchema;
    s_api.schema_open = &RimeSchemaOpen;
    s_api.config_open = &RimeConfigOpen;
    s_api.user_config_open = &RimeUserConfigOpen;
    s_api.config_close = &RimeConfigClose;
    s_api.config_get_bool = &RimeConfigGetBool;
    s_api.config_get_int = &RimeConfigGetInt;
    s_api.config_get_double = &RimeConfigGetDouble;
    s_api.config_get_string = &RimeConfigGetString;
    s_api.config_get_cstring = &RimeConfigGetCString;
    s_api.config_update_signature = &RimeConfigUpdateSignature;
    s_api.config_begin_map = &RimeConfigBeginMap;
    s_api.config_next = &RimeConfigNext;
    s_api.config_end = &RimeConfigEnd;
    s_api.simulate_key_sequence = &RimeSimulateKeySequence;
    s_api.register_module = &RimeRegisterModule;
    s_api.find_module = &RimeFindModule;
    s_api.run_task = &RimeRunTask;
    s_api.get_shared_data_dir = &RimeGetSharedDataDir;
    s_api.get_user_data_dir = &RimeGetUserDataDir;
    s_api.get_sync_dir = &RimeGetSyncDir;
    s_api.get_user_id = &RimeGetUserId;
    s_api.get_user_data_sync_dir = &RimeGetUserDataSyncDir;
    s_api.config_init = &RimeConfigInit;
    s_api.config_load_string = &RimeConfigLoadString;
    s_api.config_set_bool = &RimeConfigSetBool;
    s_api.config_set_int = &RimeConfigSetInt;
    s_api.config_set_double = &RimeConfigSetDouble;
    s_api.config_set_string = &RimeConfigSetString;
    s_api.config_get_item = &RimeConfigGetItem;
    s_api.config_set_item = &RimeConfigSetItem;
    s_api.config_clear = &RimeConfigClear;
    s_api.config_create_list = &RimeConfigCreateList;
    s_api.config_create_map = &RimeConfigCreateMap;
    s_api.config_list_size = &RimeConfigListSize;
    s_api.config_begin_list = &RimeConfigBeginList;
    s_api.get_input = &RimeGetInput;
    s_api.get_caret_pos = &RimeGetCaretPos;
    s_api.select_candidate = &RimeSelectCandidate;
    s_api.get_version = &RimeGetVersion;
    s_api.set_caret_pos = &RimeSetCaretPos;
    s_api.select_candidate_on_current_page = &RimeSelectCandidateOnCurrentPage;
    s_api.candidate_list_begin = &RimeCandidateListBegin;
    s_api.candidate_list_next = &RimeCandidateListNext;
    s_api.candidate_list_end = &RimeCandidateListEnd;
    s_api.candidate_list_from_index = &RimeCandidateListFromIndex;
    s_api.get_prebuilt_data_dir = &RimeGetPrebuiltDataDir;
    s_api.get_staging_dir = &RimeGetStagingDir;
    s_api.commit_proto = nullptr;
    s_api.context_proto = nullptr;
    s_api.status_proto = nullptr;
    s_api.get_state_label = &RimeGetStateLabel;
    s_api.delete_candidate = &RimeDeleteCandidate;
    s_api.delete_candidate_on_current_page = &RimeDeleteCandidateOnCurrentPage;
    s_api.get_state_label_abbreviated = &RimeGetStateLabelAbbreviated;
    s_api.set_input = &RimeSetInput;
    s_api.get_shared_data_dir_s = &RimeGetSharedDataDirSecure;
    s_api.get_user_data_dir_s = &RimeGetUserDataDirSecure;
    s_api.get_prebuilt_data_dir_s = &RimeGetPrebuiltDataDirSecure;
    s_api.get_staging_dir_s = &RimeGetStagingDirSecure;
    s_api.get_sync_dir_s = &RimeGetSyncDirSecure;
    s_api.highlight_candidate = &RimeHighlightCandidate;
    s_api.highlight_candidate_on_current_page =
        &RimeHighlightCandidateOnCurrentPage;
    s_api.change_page = &RimeChangePage;
  }
  return &s_api;
}
