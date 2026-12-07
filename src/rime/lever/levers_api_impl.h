// implementation of levers api

#include <rime_levers_api.h>

#include <rime/service.h>
#include <rime/lever/custom_settings.h>
#include <rime/lever/switcher_settings.h>
#include <rime/lever/user_dict_manager.h>

using namespace rime;

static CustomSettings* as_custom(RimeCustomSettings* s) {
  return reinterpret_cast<CustomSettings*>(s);
}

static SwitcherSettings* as_switcher(RimeSwitcherSettings* s) {
  return reinterpret_cast<SwitcherSettings*>(s);
}

template <class T>
static Bool customize_value(RimeCustomSettings* settings,
                            const char* key,
                            T value) {
  return Bool(as_custom(settings)->Customize(key, New<ConfigValue>(value)));
}

template <string SchemaInfo::*Field>
static const char* schema_info_field(RimeSchemaInfo* info) {
  auto* si = reinterpret_cast<SchemaInfo*>(info);
  return (si && !(si->*Field).empty()) ? (si->*Field).c_str() : NULL;
}

static RimeCustomSettings* rime_levers_custom_settings_init(
    const char* config_id,
    const char* generator_id) {
  return reinterpret_cast<RimeCustomSettings*>(new CustomSettings(
      &Service::instance().deployer(), config_id, generator_id));
}

static void rime_levers_custom_settings_destroy(RimeCustomSettings* settings) {
  delete as_custom(settings);
}

static Bool rime_levers_load_settings(RimeCustomSettings* settings) {
  return Bool(as_custom(settings)->Load());
}

static Bool rime_levers_save_settings(RimeCustomSettings* settings) {
  return Bool(as_custom(settings)->Save());
}

static Bool rime_levers_customize_bool(RimeCustomSettings* settings,
                                       const char* key,
                                       Bool value) {
  return customize_value(settings, key, bool(value));
}

static Bool rime_levers_customize_int(RimeCustomSettings* settings,
                                      const char* key,
                                      int value) {
  return customize_value(settings, key, value);
}

static Bool rime_levers_customize_double(RimeCustomSettings* settings,
                                         const char* key,
                                         double value) {
  return customize_value(settings, key, value);
}

static Bool rime_levers_customize_string(RimeCustomSettings* settings,
                                         const char* key,
                                         const char* value) {
  return customize_value(settings, key, value);
}

static Bool rime_levers_customize_item(RimeCustomSettings* settings,
                                       const char* key,
                                       RimeConfig* value) {
  Config* v = value ? reinterpret_cast<Config*>(value->ptr) : nullptr;
  return Bool(
      as_custom(settings)->Customize(key, v ? v->GetItem("") : an<ConfigItem>()));
}

static Bool rime_levers_is_first_run(RimeCustomSettings* settings) {
  return Bool(as_custom(settings)->IsFirstRun());
}

static Bool rime_levers_settings_is_modified(RimeCustomSettings* settings) {
  return Bool(as_custom(settings)->modified());
}

static Bool rime_levers_settings_get_config(RimeCustomSettings* settings,
                                            RimeConfig* config) {
  if (!config)
    return False;
  config->ptr = as_custom(settings)->config();
  return Bool(!!config->ptr);
}

static RimeSwitcherSettings* rime_levers_switcher_settings_init() {
  return reinterpret_cast<RimeSwitcherSettings*>(
      new SwitcherSettings(&Service::instance().deployer()));
}

template <class Vec, class Fill>
static Bool fill_schema_list(const Vec& src, RimeSchemaList* list, Fill fill) {
  list->size = 0;
  list->list = NULL;
  if (src.empty())
    return False;
  list->list = new RimeSchemaListItem[src.size()];
  for (const auto& elem : src)
    fill(elem, list->list[list->size++]);
  return True;
}

static Bool rime_levers_get_available_schema_list(
    RimeSwitcherSettings* settings,
    RimeSchemaList* list) {
  return fill_schema_list(
      as_switcher(settings)->available(), list,
      [](const SchemaInfo& info, RimeSchemaListItem& item) {
        item = {const_cast<char*>(info.schema_id.c_str()),
                const_cast<char*>(info.name.c_str()),
                const_cast<SchemaInfo*>(&info)};
      });
}

static Bool rime_levers_get_selected_schema_list(RimeSwitcherSettings* settings,
                                                 RimeSchemaList* list) {
  return fill_schema_list(
      as_switcher(settings)->selection(), list,
      [](const string& schema_id, RimeSchemaListItem& item) {
        item = {const_cast<char*>(schema_id.c_str()), NULL, NULL};
      });
}

static void rime_levers_schema_list_destroy(RimeSchemaList* list) {
  delete[] list->list;
  list->size = 0;
  list->list = NULL;
}

static Bool rime_levers_select_schemas(RimeSwitcherSettings* settings,
                                       const char* schema_id_list[],
                                       int count) {
  SwitcherSettings::Selection selection;
  if (count > 0)
    selection.assign(schema_id_list, schema_id_list + count);
  return Bool(as_switcher(settings)->Select(selection));
}

static const char* rime_levers_get_hotkeys(RimeSwitcherSettings* settings) {
  const string& hotkeys = as_switcher(settings)->hotkeys();
  return hotkeys.empty() ? NULL : hotkeys.c_str();
}

static Bool rime_levers_set_hotkeys(RimeSwitcherSettings* settings,
                                    const char* hotkeys) {
  return Bool(as_switcher(settings)->SetHotkeys(hotkeys));
}

static Bool rime_levers_user_dict_iterator_init(RimeUserDictIterator* iter) {
  UserDictList* list = new UserDictList;
  UserDictManager(&Service::instance().deployer()).GetUserDictList(list);
  if (list->empty()) {
    delete list;
    return False;
  }
  iter->ptr = list;
  iter->i = 0;
  return True;
}

static void rime_levers_user_dict_iterator_destroy(RimeUserDictIterator* iter) {
  delete (UserDictList*)iter->ptr;
  iter->ptr = NULL;
  iter->i = 0;
}

static const char* rime_levers_next_user_dict(RimeUserDictIterator* iter) {
  auto list = reinterpret_cast<UserDictList*>(iter->ptr);
  return (list && iter->i < list->size()) ? (*list)[iter->i++].c_str() : NULL;
}

static Bool rime_levers_backup_user_dict(const char* dict_name) {
  return Bool(UserDictManager(&Service::instance().deployer()).Backup(dict_name));
}

static Bool rime_levers_restore_user_dict(const char* snapshot_file) {
  return Bool(
      UserDictManager(&Service::instance().deployer()).Restore(path(snapshot_file)));
}

static int rime_levers_export_user_dict(const char* dict_name,
                                        const char* text_file) {
  return UserDictManager(&Service::instance().deployer())
      .Export(dict_name, path(text_file));
}

static int rime_levers_import_user_dict(const char* dict_name,
                                        const char* text_file) {
  return UserDictManager(&Service::instance().deployer())
      .Import(dict_name, path(text_file));
}

static RimeCustomApi* RIME_FLAVORED(rime_levers_get_api)() {
  static RIME_FLAVORED(RimeLeversApi) s_api = {0};
  if (!s_api.data_size) {
    RIME_STRUCT_INIT(RIME_FLAVORED(RimeLeversApi), s_api);
    s_api.custom_settings_init = rime_levers_custom_settings_init;
    s_api.custom_settings_destroy = rime_levers_custom_settings_destroy;
    s_api.load_settings = rime_levers_load_settings;
    s_api.save_settings = rime_levers_save_settings;
    s_api.customize_bool = rime_levers_customize_bool;
    s_api.customize_int = rime_levers_customize_int;
    s_api.customize_double = rime_levers_customize_double;
    s_api.customize_string = rime_levers_customize_string;
    s_api.is_first_run = rime_levers_is_first_run;
    s_api.settings_is_modified = rime_levers_settings_is_modified;
    s_api.settings_get_config = rime_levers_settings_get_config;
    s_api.switcher_settings_init = rime_levers_switcher_settings_init;
    s_api.get_available_schema_list = rime_levers_get_available_schema_list;
    s_api.get_selected_schema_list = rime_levers_get_selected_schema_list;
    s_api.schema_list_destroy = rime_levers_schema_list_destroy;
    s_api.get_schema_id = schema_info_field<&SchemaInfo::schema_id>;
    s_api.get_schema_name = schema_info_field<&SchemaInfo::name>;
    s_api.get_schema_version = schema_info_field<&SchemaInfo::version>;
    s_api.get_schema_author = schema_info_field<&SchemaInfo::author>;
    s_api.get_schema_description = schema_info_field<&SchemaInfo::description>;
    s_api.get_schema_file_path = schema_info_field<&SchemaInfo::file_path>;
    s_api.select_schemas = rime_levers_select_schemas;
    s_api.get_hotkeys = rime_levers_get_hotkeys;
    s_api.set_hotkeys = rime_levers_set_hotkeys;
    s_api.user_dict_iterator_init = rime_levers_user_dict_iterator_init;
    s_api.user_dict_iterator_destroy = rime_levers_user_dict_iterator_destroy;
    s_api.next_user_dict = rime_levers_next_user_dict;
    s_api.backup_user_dict = rime_levers_backup_user_dict;
    s_api.restore_user_dict = rime_levers_restore_user_dict;
    s_api.export_user_dict = rime_levers_export_user_dict;
    s_api.import_user_dict = rime_levers_import_user_dict;
    s_api.customize_item = rime_levers_customize_item;
  }
  return (RimeCustomApi*)&s_api;
}
