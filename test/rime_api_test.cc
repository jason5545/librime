#include <cstring>
#include <gtest/gtest.h>
#include <rime_api.h>
#include <rime_levers_api.h>

TEST(RimeApiTest, SessionAndOptionsAndProperties) {
  RimeApi* api = rime_get_api();
  ASSERT_NE(nullptr, api);
  EXPECT_NE(nullptr, api->get_version());

  RimeSessionId sid = api->create_session();
  ASSERT_NE(0u, sid);
  EXPECT_TRUE(api->find_session(sid));
  EXPECT_FALSE(api->find_session(0));
  EXPECT_FALSE(api->find_session(99999999));

  // Options
  api->set_option(sid, "test_opt", True);
  EXPECT_TRUE(api->get_option(sid, "test_opt"));
  api->set_option(sid, "test_opt", False);
  EXPECT_FALSE(api->get_option(sid, "test_opt"));
  EXPECT_FALSE(api->get_option(0, "test_opt"));

  // Properties
  char buf[64] = {0};
  EXPECT_FALSE(api->get_property(sid, "missing_prop", buf, sizeof(buf)));
  api->set_property(sid, "test_prop", "hello_world");
  EXPECT_TRUE(api->get_property(sid, "test_prop", buf, sizeof(buf)));
  EXPECT_STREQ("hello_world", buf);
  EXPECT_FALSE(api->get_property(0, "test_prop", buf, sizeof(buf)));

  // Input & Caret
  EXPECT_TRUE(api->set_input(sid, "abc"));
  EXPECT_STREQ("abc", api->get_input(sid));
  EXPECT_EQ(3u, api->get_caret_pos(sid));
  api->set_caret_pos(sid, 1);
  EXPECT_EQ(1u, api->get_caret_pos(sid));
  EXPECT_EQ(nullptr, api->get_input(0));
  EXPECT_FALSE(api->set_input(0, "abc"));
  EXPECT_EQ(0u, api->get_caret_pos(0));

  // Context / Status / Commit
  RIME_STRUCT(RimeContext, ctx);
  EXPECT_TRUE(api->get_context(sid, &ctx));
  EXPECT_NE(nullptr, ctx.composition.preedit);
  EXPECT_TRUE(api->free_context(&ctx));
  EXPECT_FALSE(api->get_context(0, &ctx));
  EXPECT_FALSE(api->get_context(sid, nullptr));
  EXPECT_FALSE(api->free_context(nullptr));

  RIME_STRUCT(RimeStatus, status);
  EXPECT_TRUE(api->get_status(sid, &status));
  EXPECT_NE(nullptr, status.schema_id);
  EXPECT_NE(nullptr, status.schema_name);
  EXPECT_TRUE(api->free_status(&status));
  EXPECT_FALSE(api->get_status(0, &status));
  EXPECT_FALSE(api->free_status(nullptr));

  RIME_STRUCT(RimeCommit, commit);
  EXPECT_FALSE(api->get_commit(sid, &commit));
  EXPECT_TRUE(api->free_commit(&commit));
  EXPECT_FALSE(api->get_commit(sid, nullptr));
  EXPECT_FALSE(api->free_commit(nullptr));

  api->clear_composition(sid);
  EXPECT_STREQ("", api->get_input(sid));

  // Candidate list on empty menu returns False
  RimeCandidateListIterator iter = {0};
  EXPECT_FALSE(api->candidate_list_begin(sid, &iter));
  EXPECT_FALSE(api->candidate_list_next(&iter));
  api->candidate_list_end(&iter);

  // Current schema
  char schema_id[64] = {0};
  EXPECT_TRUE(api->get_current_schema(sid, schema_id, sizeof(schema_id)));
  EXPECT_FALSE(api->get_current_schema(0, schema_id, sizeof(schema_id)));
  EXPECT_FALSE(api->select_schema(sid, nullptr));
  EXPECT_FALSE(api->select_schema(0, "default"));

  // Candidate actions on invalid session
  EXPECT_FALSE(api->select_candidate(0, 0));
  EXPECT_FALSE(api->select_candidate_on_current_page(0, 0));
  EXPECT_FALSE(api->highlight_candidate(0, 0));
  EXPECT_FALSE(api->highlight_candidate_on_current_page(0, 0));
  EXPECT_FALSE(api->delete_candidate(0, 0));
  EXPECT_FALSE(api->delete_candidate_on_current_page(0, 0));
  EXPECT_FALSE(api->change_page(0, False));

  // State labels
  RimeStringSlice sl = api->get_state_label_abbreviated(0, "ascii_mode", True, False);
  EXPECT_EQ(nullptr, sl.str);
  EXPECT_EQ(0u, sl.length);

  EXPECT_TRUE(api->destroy_session(sid));
  EXPECT_FALSE(api->find_session(sid));
}

TEST(RimeApiTest, ConfigApiAndIterators) {
  RimeApi* api = rime_get_api();
  RimeConfig cfg = {nullptr};
  ASSERT_TRUE(api->config_init(&cfg));
  EXPECT_FALSE(api->config_init(&cfg));  // already initialized

  const char* yaml =
      "flag: true\n"
      "count: 42\n"
      "ratio: 3.5\n"
      "label: hello\n"
      "items:\n"
      "  - one\n"
      "  - two\n"
      "nested:\n"
      "  a: 1\n"
      "  b: 2\n";
  ASSERT_TRUE(api->config_load_string(&cfg, yaml));

  Bool b = False;
  EXPECT_TRUE(api->config_get_bool(&cfg, "flag", &b));
  EXPECT_TRUE(b);
  int iv = 0;
  EXPECT_TRUE(api->config_get_int(&cfg, "count", &iv));
  EXPECT_EQ(42, iv);
  double dv = 0.0;
  EXPECT_TRUE(api->config_get_double(&cfg, "ratio", &dv));
  EXPECT_DOUBLE_EQ(3.5, dv);
  char sbuf[64] = {0};
  EXPECT_TRUE(api->config_get_string(&cfg, "label", sbuf, sizeof(sbuf)));
  EXPECT_STREQ("hello", sbuf);
  EXPECT_STREQ("hello", api->config_get_cstring(&cfg, "label"));
  EXPECT_EQ(nullptr, api->config_get_cstring(&cfg, "nonexistent"));

  // Setters
  EXPECT_TRUE(api->config_set_bool(&cfg, "flag2", False));
  EXPECT_TRUE(api->config_get_bool(&cfg, "flag2", &b));
  EXPECT_FALSE(b);
  EXPECT_TRUE(api->config_set_int(&cfg, "count2", 99));
  EXPECT_TRUE(api->config_get_int(&cfg, "count2", &iv));
  EXPECT_EQ(99, iv);
  EXPECT_TRUE(api->config_set_double(&cfg, "ratio2", 1.25));
  EXPECT_TRUE(api->config_get_double(&cfg, "ratio2", &dv));
  EXPECT_DOUBLE_EQ(1.25, dv);
  EXPECT_TRUE(api->config_set_string(&cfg, "label2", "world"));
  EXPECT_STREQ("world", api->config_get_cstring(&cfg, "label2"));

  // List & Map creation and iteration
  EXPECT_EQ(2u, api->config_list_size(&cfg, "items"));
  EXPECT_EQ(0u, api->config_list_size(&cfg, "missing"));

  RimeConfigIterator it;
  ASSERT_TRUE(api->config_begin_list(&it, &cfg, "items"));
  ASSERT_TRUE(api->config_next(&it));
  EXPECT_EQ(0, it.index);
  EXPECT_STREQ("@0", it.key);
  EXPECT_STREQ("items/@0", it.path);
  EXPECT_STREQ("one", api->config_get_cstring(&cfg, it.path));
  ASSERT_TRUE(api->config_next(&it));
  EXPECT_EQ(1, it.index);
  EXPECT_STREQ("@1", it.key);
  EXPECT_STREQ("items/@1", it.path);
  EXPECT_STREQ("two", api->config_get_cstring(&cfg, it.path));
  EXPECT_FALSE(api->config_next(&it));
  api->config_end(&it);

  ASSERT_TRUE(api->config_begin_map(&it, &cfg, "nested"));
  int map_count = 0;
  while (api->config_next(&it)) {
    ++map_count;
    EXPECT_NE(nullptr, it.key);
    EXPECT_NE(nullptr, it.path);
  }
  EXPECT_EQ(2, map_count);
  api->config_end(&it);

  // Get/Set item, CreateList/CreateMap, Clear
  RimeConfig sub = {nullptr};
  ASSERT_TRUE(api->config_get_item(&cfg, "nested", &sub));
  EXPECT_TRUE(api->config_set_item(&cfg, "nested_copy", &sub));
  EXPECT_TRUE(api->config_get_int(&cfg, "nested_copy/a", &iv));
  EXPECT_EQ(1, iv);
  EXPECT_TRUE(api->config_close(&sub));

  EXPECT_TRUE(api->config_create_list(&cfg, "new_list"));
  EXPECT_EQ(0u, api->config_list_size(&cfg, "new_list"));
  EXPECT_TRUE(api->config_create_map(&cfg, "new_map"));
  EXPECT_TRUE(api->config_clear(&cfg, "label2"));
  EXPECT_EQ(nullptr, api->config_get_cstring(&cfg, "label2"));

  // Null safety
  EXPECT_FALSE(api->config_get_bool(nullptr, "flag", &b));
  EXPECT_FALSE(api->config_get_int(nullptr, "count", &iv));
  EXPECT_FALSE(api->config_get_double(nullptr, "ratio", &dv));
  EXPECT_FALSE(api->config_get_string(nullptr, "label", sbuf, sizeof(sbuf)));
  EXPECT_FALSE(api->config_set_string(&cfg, "x", nullptr));

  EXPECT_TRUE(api->config_close(&cfg));
  EXPECT_FALSE(api->config_close(&cfg));
}

TEST(RimeApiTest, DataDirsAndLeversApi) {
  RimeApi* api = rime_get_api();
  char buf[256] = {0};

  api->get_shared_data_dir_s(buf, sizeof(buf));
  EXPECT_STREQ(api->get_shared_data_dir(), buf);
  api->get_user_data_dir_s(buf, sizeof(buf));
  EXPECT_STREQ(api->get_user_data_dir(), buf);
  api->get_prebuilt_data_dir_s(buf, sizeof(buf));
  EXPECT_STREQ(api->get_prebuilt_data_dir(), buf);
  api->get_staging_dir_s(buf, sizeof(buf));
  EXPECT_STREQ(api->get_staging_dir(), buf);
  api->get_sync_dir_s(buf, sizeof(buf));
  EXPECT_STREQ(api->get_sync_dir(), buf);
  EXPECT_NE(nullptr, api->get_user_id());

  // Levers API
  RimeModule* mod = api->find_module("levers");
  ASSERT_NE(nullptr, mod);
  auto* levers = reinterpret_cast<RimeLeversApi*>(mod->get_api());
  ASSERT_NE(nullptr, levers);

  RimeCustomSettings* cs =
      levers->custom_settings_init("rime_api_test_custom", "rime_test");
  ASSERT_NE(nullptr, cs);
  EXPECT_TRUE(levers->customize_bool(cs, "k_bool", True));
  EXPECT_TRUE(levers->customize_int(cs, "k_int", 7));
  EXPECT_TRUE(levers->customize_double(cs, "k_dbl", 2.5));
  EXPECT_TRUE(levers->customize_string(cs, "k_str", "val"));
  EXPECT_TRUE(levers->settings_is_modified(cs));

  RimeConfig cs_cfg = {nullptr};
  EXPECT_TRUE(levers->settings_get_config(cs, &cs_cfg));
  EXPECT_NE(nullptr, cs_cfg.ptr);
  EXPECT_FALSE(levers->settings_get_config(cs, nullptr));

  RimeConfig item = {nullptr};
  ASSERT_TRUE(api->config_init(&item));
  ASSERT_TRUE(api->config_load_string(&item, "x: 1\n"));
  EXPECT_TRUE(levers->customize_item(cs, "k_item", &item));
  api->config_close(&item);
  levers->custom_settings_destroy(cs);

  EXPECT_EQ(nullptr, levers->get_schema_id(nullptr));
  EXPECT_EQ(nullptr, levers->get_schema_name(nullptr));
  EXPECT_EQ(nullptr, levers->get_schema_version(nullptr));
  EXPECT_EQ(nullptr, levers->get_schema_author(nullptr));
  EXPECT_EQ(nullptr, levers->get_schema_description(nullptr));
  EXPECT_EQ(nullptr, levers->get_schema_file_path(nullptr));
}
