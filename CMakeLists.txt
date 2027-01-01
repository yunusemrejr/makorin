cmake_minimum_required(VERSION 3.22)
project(makorin VERSION 0.14.0 LANGUAGES CXX)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "Makorin targets Debian-based Linux")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
find_package(OpenSSL REQUIRED COMPONENTS Crypto)
find_package(Threads REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(ICU REQUIRED COMPONENTS uc i18n)
find_path(JSON_INCLUDE_DIR nlohmann/json.hpp REQUIRED)
find_path(CURL_INCLUDE_DIR curl/curl.h REQUIRED)
find_library(CURL_LIBRARY NAMES curl libcurl.so.4 REQUIRED)
add_library(core STATIC src/runtime.cpp src/state.cpp src/index.cpp src/mcp.cpp src/provider.cpp)
function(embed_guide name var families count)
  set(path "${CMAKE_CURRENT_SOURCE_DIR}/resources/${name}.md")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${path}")
  file(READ "${path}" contents)
  string(REGEX MATCHALL "[*][*][${families}][0-9][0-9][*][*]" ids "${contents}")
  list(LENGTH ids found)
  if(NOT found EQUAL count)
    message(FATAL_ERROR "Expected ${count} patterns in ${name}")
  endif()
  set(${var} "${contents}" PARENT_SCOPE)
  install(FILES "${path}" DESTINATION share/makorin)
endfunction()
embed_guide(UI_UX_and_Copywriting_Slop GUIDE_TEXT VWPDACTR 400)
embed_guide(Harness_Awareness HARNESS_TEXT H 30)
embed_guide(Software_Engineering ENGINEERING_TEXT E 62)
embed_guide(Delivery DELIVERY_TEXT Q 10)
set(constitution "${CMAKE_CURRENT_SOURCE_DIR}/resources/Constitution.md")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${constitution}")
file(READ "${constitution}" CONSTITUTION_TEXT)
string(REGEX MATCHALL "\n[0-9]+[.] " articles "${CONSTITUTION_TEXT}")
string(REGEX REPLACE "[^0-9]" "" order "${articles}")
if(NOT CONSTITUTION_TEXT MATCHES "^# Makorin constitution v[0-9]+\n" OR
   NOT order STREQUAL "12345678" OR NOT CONSTITUTION_TEXT MATCHES "Never claim unmeasured improvements[.]\n$")
  message(FATAL_ERROR "Incomplete or unversioned Makorin constitution")
endif()
install(FILES "${constitution}" DESTINATION share/makorin)
string(SHA256 RULE_SHA "${CONSTITUTION_TEXT}${GUIDE_TEXT}${HARNESS_TEXT}${ENGINEERING_TEXT}${DELIVERY_TEXT}")
string(SUBSTRING "${RULE_SHA}" 0 16 RULE_VERSION)
configure_file(src/constitution.hpp.in generated/constitution.hpp @ONLY)
configure_file(src/guide.hpp.in generated/guide.hpp @ONLY)
configure_file(src/version.hpp.in generated/version.hpp @ONLY)
target_include_directories(core PUBLIC src ${CMAKE_CURRENT_BINARY_DIR}/generated ${JSON_INCLUDE_DIR} ${CURL_INCLUDE_DIR})
target_link_libraries(core PUBLIC OpenSSL::Crypto Threads::Threads ICU::uc ICU::i18n SQLite::SQLite3 ${CURL_LIBRARY})
target_precompile_headers(core PRIVATE <nlohmann/json.hpp>)
target_compile_options(core PRIVATE -Wall -Wextra -Wpedantic)
target_sources(core PRIVATE src/jobs.cpp src/progress.cpp src/diagnostics.cpp src/router.cpp src/catalog.cpp src/ranking.cpp src/supervision.cpp src/context.cpp src/inspect.cpp src/engine.cpp src/engine_helpers.cpp src/engine_review.cpp src/turn.cpp src/accounting.cpp src/evidence.cpp src/bridge.cpp src/actions.cpp src/web.cpp src/antigravity.cpp src/secrets.cpp src/guards.cpp src/spill.cpp src/session_ops.cpp src/session_search.cpp src/lsp.cpp)
target_sources(core PRIVATE src/quality.cpp src/terminal_text.cpp src/terminal.cpp src/commands.cpp src/session_commands.cpp src/repository.cpp src/config_overlay.cpp src/text_actions.cpp src/execution_mode.cpp src/trajectory.cpp src/hooks.cpp src/plan.cpp src/profiles.cpp src/diffapply.cpp src/serve.cpp src/trust.cpp src/compaction.cpp src/cli_options.cpp src/directives.cpp)
install(FILES
  directives/antislop.md
  directives/browseruse.md
  directives/cleancodebase.md
  directives/codebaseisimportant.md
  directives/computer.md
  directives/computeruse.md
  directives/engineering.md
  directives/git.md
  directives/harness.md
  directives/linesofcode.md
  directives/refactoring.md
  directives/safeguards.md
  directives/sessions.md
  directives/skills.md
  directives/subagents.md
  directives/system-awareness.md
  directives/websearch.md
  directives/yuntools.md
  DESTINATION share/makorin/directives)
add_executable(makorin src/main.cpp)
target_link_libraries(makorin PRIVATE core)
target_precompile_headers(makorin REUSE_FROM core)
install(TARGETS makorin RUNTIME DESTINATION bin)
include(CTest)
if(BUILD_TESTING)
  add_executable(provider_smoke EXCLUDE_FROM_ALL tests/live.cpp)
  target_link_libraries(provider_smoke PRIVATE core)
  target_precompile_headers(provider_smoke REUSE_FROM core)
  add_executable(makorin_tests tests/main.cpp tests/provider.cpp tests/engine.cpp
    tests/actions.cpp tests/diagnostics.cpp tests/delegation.cpp tests/catalog.cpp tests/ranking.cpp tests/intelligence.cpp tests/faults.cpp tests/inspect.cpp tests/journal.cpp tests/mcp.cpp tests/index.cpp tests/bridge.cpp tests/web.cpp tests/miniswe.cpp tests/harness_ext.cpp tests/mini_features.cpp)
  target_link_libraries(makorin_tests PRIVATE core)
  target_link_options(makorin_tests PRIVATE -Wl,--wrap=fsync)
  target_precompile_headers(makorin_tests REUSE_FROM core)
  # Give each turn fixture family its own process and failure boundary.
  foreach(suite core turns_execution turns_reliability turns_goals turns_recovery
                integrations miniswe mini)
    add_test(NAME contracts_${suite} COMMAND makorin_tests --suite ${suite})
    set_tests_properties(contracts_${suite} PROPERTIES TIMEOUT 60 LABELS contracts)
  endforeach()
  add_executable(index_cache tests/index.cpp)
  target_compile_definitions(index_cache PRIVATE MK_INDEX_MOCK_EMBED)
  target_link_libraries(index_cache PRIVATE core)
  add_test(NAME index_cache COMMAND index_cache)
  set_tests_properties(index_cache PROPERTIES TIMEOUT 60)
endif()
if(BUILD_TESTING)
  add_executable(terminal_test tests/cli.cpp)
  target_link_libraries(terminal_test PRIVATE core util)
  target_precompile_headers(terminal_test REUSE_FROM core)
  add_test(NAME terminal COMMAND terminal_test $<TARGET_FILE:makorin>)
  set_tests_properties(terminal PROPERTIES TIMEOUT 25)
  add_executable(mock_lsp tests/mock_lsp.cpp)
  target_include_directories(mock_lsp PRIVATE ${JSON_INCLUDE_DIR})
  target_compile_options(mock_lsp PRIVATE -Wall -Wextra -Wpedantic)
  add_executable(deepseek_harness_tests tests/deepseek_harness.cpp)
  target_link_libraries(deepseek_harness_tests PRIVATE core)
  target_precompile_headers(deepseek_harness_tests REUSE_FROM core)
  target_compile_options(deepseek_harness_tests PRIVATE -Wall -Wextra -Wpedantic)
  add_test(NAME deepseek_harness COMMAND deepseek_harness_tests $<TARGET_FILE:mock_lsp> $<TARGET_FILE:makorin>)
  set_tests_properties(deepseek_harness PROPERTIES TIMEOUT 45)
endif()
