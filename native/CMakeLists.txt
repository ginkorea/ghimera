# ghimera-native: the one collector's native core (docs/NATIVE.md).
# Conventions: CMake >= 3.20, Ninja, -Wall -Wextra,
# a sanitizer option, ctest. C++20 for std::chrono time zones.
cmake_minimum_required(VERSION 3.20)
project(ghimera_native LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

option(GHN_SANITIZE "Build with AddressSanitizer and UBSan" OFF)
option(GHN_IMPERSONATE "Link libcurl-impersonate (a real browser's TLS/HTTP2 fingerprint)" OFF)
set(GHN_IMPERSONATE_DIR "" CACHE PATH "Directory holding libcurl-impersonate.so and include/")

if(GHN_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined)
endif()
add_compile_options(-Wall -Wextra -Wno-unused-parameter)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBXML2 REQUIRED IMPORTED_TARGET libxml-2.0)
pkg_check_modules(SQLITE3 REQUIRED IMPORTED_TARGET sqlite3)
pkg_check_modules(PCRE2 REQUIRED IMPORTED_TARGET libpcre2-8)
pkg_check_modules(ZLIB REQUIRED IMPORTED_TARGET zlib)
pkg_check_modules(MINIZIP REQUIRED IMPORTED_TARGET minizip)
pkg_check_modules(OPENSSL REQUIRED IMPORTED_TARGET libcrypto)
find_package(Threads REQUIRED)

include(compatibility/labels.cmake)
ghn_labels(records)
ghn_labels(external)
ghn_labels(index)
ghn_labels(mtproto)
ghn_labels(streams)
ghn_labels(video)
ghn_labels(posts)
ghn_labels(handoff)
ghn_labels(layout)
ghn_labels(events)
ghn_labels(messages)
ghn_labels(boards)
ghn_record_shapes()

add_library(ghn_core STATIC
  src/record_contract.cpp
  src/json.cpp src/names.cpp src/util.cpp src/rx.cpp src/url.cpp src/schedule.cpp src/spec.cpp src/watch_format.cpp src/dates.cpp
  src/html.cpp src/publisher.cpp src/publisher_state.cpp src/sitemap.cpp src/index.cpp src/records.cpp src/api.cpp src/api_page.cpp src/atproto_config.cpp src/atproto_stream.cpp src/atproto_import.cpp src/api_config.cpp src/video_config.cpp src/video_channel.cpp src/video_import.cpp src/mtproto_config.cpp src/mtproto_channels.cpp src/mtproto_import.cpp src/spec_checks.cpp src/owner_post_config.cpp src/owner_post.cpp src/owner_post_comments.cpp src/owner_post_import.cpp src/event_format.cpp src/first_alert.cpp src/first_alert_state.cpp src/state.cpp src/state_handoff.cpp src/reader_layout.cpp src/commit_group.cpp src/outbox_codec.cpp src/retained.cpp src/repack.cpp src/policy.cpp src/fetch.cpp src/pace.cpp src/forum.cpp src/forum_markup.cpp src/bbs_article.cpp src/numbered_board.cpp src/forum_growth.cpp src/item.cpp
  src/sink.cpp src/delivery_checkpoint.cpp src/delivery_plan.cpp src/media.cpp src/movement.cpp src/pageviews.cpp src/ranking.cpp src/sse.cpp src/runner.cpp src/runner_discovery.cpp src/reader.cpp src/picture_ability.cpp src/page_revisits.cpp
  src/reader_policy.cpp src/recipe_policy.cpp src/service_capabilities.cpp src/forum_reader.cpp src/item_evidence.cpp
  src/alerts_reader.cpp src/owner_post_reader.cpp src/message_policy.cpp src/messages_reader.cpp src/ranking_reader.cpp src/channel_reader.cpp src/stream_reader.cpp src/video_reader.cpp
  src/comments.cpp src/article_comments.cpp src/thread_comments.cpp src/video_comments.cpp src/artifact_reader.cpp src/artifact_cache.cpp src/artifact_policy.cpp src/warc.cpp src/bulk.cpp src/artifact_store.cpp src/structured.cpp src/published_media.cpp src/rows_reader.cpp src/try.cpp src/extraction_review.cpp src/site_discovery.cpp src/discovery_links.cpp src/discovery_frontier.cpp src/coverage.cpp src/run_reports.cpp src/golive.cpp src/running_api.cpp src/profiles.cpp src/delegation.cpp src/delegated_jobs.cpp src/delegated_evidence.cpp src/triggers.cpp src/maintenance.cpp src/compaction.cpp src/recovery_bundle.cpp src/recovery_archive.cpp src/recovery_witness.cpp src/operations.cpp src/control.cpp src/worker.cpp src/gateway.cpp src/service.cpp src/search.cpp src/standing.cpp src/decision_book.cpp src/watch_files.cpp src/listing.cpp src/tor.cpp src/nfkc.cpp src/reading.cpp src/sealed.cpp src/pages.cpp src/page_collector.cpp src/page_reader.cpp src/page_frontier.cpp src/language.cpp src/copies.cpp src/pictures.cpp
  src/retrieval.cpp src/rerank.cpp src/local_rerank.cpp src/corpus_records.cpp src/corpus.cpp src/rerank_run.cpp src/recall.cpp src/store_command.cpp
  src/private_store.cpp src/record_shapes.cpp src/run_journal.cpp src/model_log.cpp src/search_history.cpp src/source_work.cpp src/source_versions.cpp src/run_log.cpp src/records_command.cpp
  src/deployment.cpp
  src/publication_manifest.cpp src/publication_disclosure.cpp src/publication_audit.cpp src/publication_retention.cpp src/publication_metadata.cpp src/publication_migration.cpp src/publication_research.cpp src/publication_feed.cpp src/publication_worker.cpp src/publication_queue.cpp src/publication_policy.cpp src/publication_command.cpp src/publication_io.cpp src/publication_evidence.cpp
  src/delivery.cpp src/delivery_sinks.cpp src/delivery_worker.cpp src/delivery_command.cpp src/private_api.cpp src/credentials.cpp src/refusals.cpp src/service_settings.cpp src/resources.cpp
  src/graph_records.cpp src/graph.cpp src/graph_jobs.cpp src/graph_semantics.cpp src/graph_identity.cpp src/graph_planning.cpp src/graph_command.cpp
  src/record_json.cpp src/reply_shape.cpp src/reply_rules.cpp src/ai_texts.cpp src/ai_prompt.cpp src/model_config.cpp src/ai_client.cpp src/evidence.cpp src/ai_role.cpp
  src/devtools.cpp src/browser_records.cpp src/browser_log.cpp src/source_feeds.cpp src/sealed_browser.cpp src/dynamic.cpp src/attended.cpp src/assistance.cpp
  src/run_steps.cpp src/run_vectors.cpp src/scoring.cpp src/judgment.cpp src/collect.cpp src/collect_scope.cpp src/references.cpp src/page_record.cpp
  src/research_records.cpp src/research_recipe.cpp src/research.cpp src/research_check.cpp src/research_command.cpp src/research_executor.cpp src/research_service.cpp src/result_archive.cpp src/source_rules.cpp src/profile_reader.cpp src/runner_pages.cpp src/question.cpp
  src/doc_tree.cpp src/docx.cpp src/pdf_layout.cpp src/page_models.cpp src/page_inference.cpp src/raster.cpp src/pdfium.cpp src/ocr.cpp src/document_helper.cpp src/documents.cpp src/document_command.cpp src/local_inputs.cpp src/vision.cpp src/page_transcriber.cpp src/picture_words.cpp src/picture_stage.cpp src/question_documents.cpp src/run_tools.cpp src/source_check.cpp)
target_include_directories(ghn_core PUBLIC src "${CMAKE_CURRENT_BINARY_DIR}")
target_include_directories(ghn_core SYSTEM PRIVATE third_party)
target_link_libraries(ghn_core PUBLIC PkgConfig::LIBXML2 PkgConfig::SQLITE3 PkgConfig::PCRE2 PkgConfig::ZLIB
  PkgConfig::OPENSSL PkgConfig::MINIZIP Threads::Threads ${CMAKE_DL_LIBS})

include(CTest)
option(GHN_PARQUET "Enable the native Parquet/Zstandard publication archive" OFF)
option(GHN_ZSTD "Enable the native JSON Lines/Zstandard publication archive" ${GHN_PARQUET})
target_sources(ghn_core PRIVATE src/qualification.cpp src/qualification_plan.cpp src/qualification_sample.cpp src/qualification_verify.cpp)
target_sources(ghn_core PRIVATE src/publication_codec.cpp src/publication_recipient.cpp
    src/publication_archive.cpp src/publication_seal.cpp src/publication_catalog.cpp src/publication_packer.cpp src/publication_retirement.cpp
    src/publication_volume.cpp src/publication_automation.cpp)
if(GHN_ZSTD OR GHN_PARQUET OR (BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux"))
  pkg_check_modules(ZSTD QUIET IMPORTED_TARGET libzstd)
endif()
if(GHN_ZSTD OR GHN_PARQUET)
  if(NOT ZSTD_FOUND)
    message(FATAL_ERROR "Native archive compression requires libzstd")
  endif()
  target_link_libraries(ghn_core PRIVATE PkgConfig::ZSTD)
  set_property(SOURCE src/publication_codec.cpp APPEND PROPERTY COMPILE_DEFINITIONS GHN_ZSTD)
endif()
if(GHN_PARQUET)
  find_path(GHN_ARROW_HEADERS arrow/api.h REQUIRED)
  find_library(GHN_ARROW_LIBRARY NAMES arrow REQUIRED)
  find_library(GHN_PARQUET_LIBRARY NAMES parquet REQUIRED)
  target_include_directories(ghn_core SYSTEM PRIVATE "${GHN_ARROW_HEADERS}")
  target_link_libraries(ghn_core PRIVATE "${GHN_PARQUET_LIBRARY}" "${GHN_ARROW_LIBRARY}")
  set_property(SOURCE src/publication_codec.cpp APPEND PROPERTY COMPILE_DEFINITIONS GHN_PARQUET)
endif()

option(GHN_TOKENIZERS "Build the optional native Hugging Face Tokenizers adapter" OFF)
if(GHN_TOKENIZERS)
  target_sources(ghn_core PRIVATE src/safetensors.cpp)
  find_program(CARGO_EXECUTABLE cargo REQUIRED)
  set(tokenizer_source "${CMAKE_CURRENT_SOURCE_DIR}/tokenizers")
  set(tokenizer_target "${CMAKE_CURRENT_BINARY_DIR}/tokenizers")
  set(tokenizer_lib "${tokenizer_target}/release/libghimera_tokenizers.a")
  add_custom_command(OUTPUT "${tokenizer_lib}"
    COMMAND "${CARGO_EXECUTABLE}" build --release --locked --manifest-path "${tokenizer_source}/Cargo.toml"
            --target-dir "${tokenizer_target}"
    DEPENDS tokenizers/Cargo.toml tokenizers/Cargo.lock tokenizers/src/lib.rs VERBATIM)
  add_custom_target(ghn_tokenizers DEPENDS "${tokenizer_lib}")
  add_dependencies(ghn_core ghn_tokenizers)
  target_link_libraries(ghn_core PRIVATE "${tokenizer_lib}")
  set_property(SOURCE src/local_rerank.cpp tests/test_store.cpp APPEND PROPERTY COMPILE_DEFINITIONS GHN_TOKENIZERS)
endif()

option(GHN_ONNX "Enable pinned CPU ONNX models in sealed PDF and reranking workers" OFF)
if(GHN_ONNX)
  find_path(GHN_ONNX_HEADERS onnxruntime_cxx_api.h PATH_SUFFIXES onnxruntime REQUIRED)
  find_library(GHN_ONNX_LIBRARY NAMES onnxruntime REQUIRED)
  find_path(GHN_ONNX_PROTO_HEADERS onnx/onnx-ml.pb.h REQUIRED)
  find_library(GHN_ONNX_PROTO_LIBRARY NAMES onnx_proto REQUIRED)
  pkg_check_modules(PROTOBUF REQUIRED IMPORTED_TARGET protobuf)
  target_sources(ghn_core PRIVATE src/onnx_guard.cpp)
  set_property(SOURCE src/onnx_guard.cpp APPEND PROPERTY COMPILE_OPTIONS "-isystem${GHN_ONNX_PROTO_HEADERS}")
  set_property(SOURCE src/page_inference.cpp src/local_rerank.cpp APPEND PROPERTY COMPILE_DEFINITIONS GHN_ONNX)
  set_property(SOURCE src/page_inference.cpp src/local_rerank.cpp APPEND PROPERTY COMPILE_OPTIONS "-isystem${GHN_ONNX_HEADERS}")
  target_link_libraries(ghn_core PRIVATE "${GHN_ONNX_LIBRARY}" "${GHN_ONNX_PROTO_LIBRARY}" PkgConfig::PROTOBUF)
endif()
if(GHN_IMPERSONATE)
  if(NOT GHN_IMPERSONATE_DIR)
    message(FATAL_ERROR "GHN_IMPERSONATE needs GHN_IMPERSONATE_DIR (libcurl-impersonate release directory)")
  endif()
  target_include_directories(ghn_core PUBLIC ${GHN_IMPERSONATE_DIR}/include)
  target_compile_definitions(ghn_core PUBLIC GHN_IMPERSONATE=1)
  target_link_libraries(ghn_core PUBLIC ${GHN_IMPERSONATE_DIR}/libcurl-impersonate.so)
  # the build finds the release directory; an installed bundle finds lib/ beside bin/
  set(CMAKE_BUILD_RPATH "${GHN_IMPERSONATE_DIR};\$ORIGIN/../lib")
else()
  pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)
  target_link_libraries(ghn_core PUBLIC PkgConfig::CURL)
endif()

add_executable(ghimera-native src/main.cpp)
set_target_properties(ghimera-native PROPERTIES
  INSTALL_RPATH "\$ORIGIN/../lib"
  INSTALL_RPATH_USE_LINK_PATH FALSE)
target_link_libraries(ghimera-native PRIVATE ghn_core)
install(TARGETS ghimera-native RUNTIME DESTINATION bin)

if(BUILD_TESTING)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # The installed binary contains no injection hooks.
  if(ZSTD_FOUND)
    add_executable(ghn_encoding_trial EXCLUDE_FROM_ALL tests/encoding_trial.cpp)
    target_link_libraries(ghn_encoding_trial PRIVATE ghn_core PkgConfig::ZSTD)
  endif()
  option(GHN_PARQUET_TRIAL "Compare synthetic item encodings with Arrow C++ and Parquet" OFF)
  if(GHN_PARQUET_TRIAL)
    if(NOT ZSTD_FOUND)
      message(FATAL_ERROR "GHN_PARQUET_TRIAL requires libzstd")
    endif()
    find_path(GHN_ARROW_HEADERS arrow/json/api.h REQUIRED)
    find_library(GHN_ARROW_LIBRARY NAMES arrow REQUIRED)
    find_library(GHN_PARQUET_LIBRARY NAMES parquet REQUIRED)
    add_executable(ghn_parquet_trial tests/parquet_trial.cpp)
    target_include_directories(ghn_parquet_trial SYSTEM PRIVATE "${GHN_ARROW_HEADERS}")
    target_link_libraries(ghn_parquet_trial PRIVATE ghn_core PkgConfig::ZSTD "${GHN_PARQUET_LIBRARY}" "${GHN_ARROW_LIBRARY}")
  endif()
  add_executable(ghn_commit_trial EXCLUDE_FROM_ALL tests/commit_trial.cpp)
  target_link_libraries(ghn_commit_trial PRIVATE ghn_core)
  add_executable(ghn_write_profile EXCLUDE_FROM_ALL src/main.cpp tests/write_profile.cpp)
  target_link_libraries(ghn_write_profile PRIVATE ghn_core)
  target_link_options(ghn_write_profile PRIVATE "LINKER:--wrap=sqlite3_exec,--wrap=sqlite3_step")
  add_executable(ghn_fault_cli EXCLUDE_FROM_ALL src/main.cpp tests/storage_faults.cpp)
  target_link_libraries(ghn_fault_cli PRIVATE ghn_core)
  target_link_options(ghn_fault_cli PRIVATE
    "LINKER:--wrap=openat,--wrap=write,--wrap=fwrite,--wrap=fsync,--wrap=rename,--wrap=renameat2,--wrap=link,--wrap=linkat,--wrap=unlinkat,--wrap=sqlite3_exec,--wrap=sqlite3_step")
endif()
add_executable(ghn_tests tests/test_main.cpp tests/test_core.cpp tests/test_profiles.cpp tests/test_artifacts.cpp tests/test_names.cpp tests/test_runner.cpp tests/test_forum.cpp
  tests/test_sink.cpp tests/test_media.cpp tests/test_stream.cpp tests/test_reach.cpp tests/test_search.cpp tests/test_watch.cpp tests/test_golive.cpp tests/test_language.cpp tests/test_pages.cpp tests/test_fetching.cpp tests/test_read.cpp tests/test_store.cpp tests/test_records.cpp
  tests/test_publication.cpp tests/test_delivery.cpp tests/test_service.cpp tests/test_graph.cpp
  tests/test_ai.cpp tests/test_collect.cpp tests/test_research.cpp tests/test_research_command.cpp tests/test_research_service.cpp tests/test_question.cpp tests/test_browser.cpp tests/test_browser_real.cpp tests/test_documents.cpp tests/test_vision.cpp tests/test_page_models.cpp tests/test_sources.cpp)
target_link_libraries(ghn_tests PRIVATE ghn_core)
if(GHN_ONNX)
  target_sources(ghn_tests PRIVATE tests/test_page_inference.cpp)
  set_property(SOURCE tests/test_store.cpp APPEND PROPERTY COMPILE_DEFINITIONS GHN_ONNX)
endif()
if(GHN_SANITIZE)
  set(GHN_SEALED_TEST_BINARY "" CACHE FILEPATH "Unsanitized test helper for address-limited subprocesses")
  if(GHN_SEALED_TEST_BINARY)
    if(NOT IS_ABSOLUTE "${GHN_SEALED_TEST_BINARY}" OR NOT EXISTS "${GHN_SEALED_TEST_BINARY}")
      message(FATAL_ERROR "Supply the absolute path of the release ghn_tests built from the same source")
    endif()
    # The real memory limit is incompatible with ASan shadow memory. Only
    # the test executable uses the separate release helper, even in ASan builds.
    target_sources(ghn_tests PRIVATE src/sealed.cpp)
    set_property(SOURCE src/sealed.cpp APPEND PROPERTY COMPILE_DEFINITIONS
      "$<$<STREQUAL:$<TARGET_PROPERTY:NAME>,ghn_tests>:GHN_SEALED_TEST_BINARY=\"${GHN_SEALED_TEST_BINARY}\">")
  endif()
endif()
# The engines that read documents are no build dependency. Tests that need one are skipped, with a word
# saying so, unless it is named here or found in the Python version's own environment.
get_filename_component(GHN_PROJECT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
file(GLOB GHN_FOUND_PDFIUM "${GHN_PROJECT_ROOT}/.venv/lib/python3*/site-packages/pypdfium2_raw/libpdfium.so")
list(LENGTH GHN_FOUND_PDFIUM GHN_PDFIUM_COUNT)
if(NOT GHN_PDFIUM_COUNT EQUAL 1)
  set(GHN_FOUND_PDFIUM "")
endif()
find_file(GHN_FOUND_TESSERACT NAMES libtesseract.so.5 libtesseract.so.5.5 PATHS /usr/lib64 /usr/lib/x86_64-linux-gnu /usr/lib/aarch64-linux-gnu)
find_path(GHN_FOUND_TESSDATA eng.traineddata PATHS /usr/share/tesseract/tessdata /usr/share/tesseract-ocr/5/tessdata)
set(GHN_TEST_PDFIUM "${GHN_FOUND_PDFIUM}" CACHE FILEPATH "PDFium library for the tests")
target_compile_definitions(ghn_tests PRIVATE GHN_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
  GHN_PDFIUM="${GHN_TEST_PDFIUM}" GHN_TESSERACT="$<$<BOOL:${GHN_FOUND_TESSERACT}>:${GHN_FOUND_TESSERACT}>" GHN_TESSDATA="$<$<BOOL:${GHN_FOUND_TESSDATA}>:${GHN_FOUND_TESSDATA}>")
add_test(NAME ghn_tests COMMAND ghn_tests)

find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
  if(TARGET ghn_parquet_trial)
    add_test(NAME ghn_parquet_trial COMMAND ${Python3_EXECUTABLE} ${GHN_PROJECT_ROOT}/scripts/benchmark_artifacts.py
      $<TARGET_FILE:ghimera-native> --parquet-trial $<TARGET_FILE:ghn_parquet_trial>)
  endif()
  add_test(NAME ghn_reader_conversion COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/reader_conversion.py
    $<TARGET_FILE:ghimera-native>)
  add_test(NAME ghn_reader_pages COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/reader_pages.py
    $<TARGET_FILE:ghimera-native>)
  add_test(NAME ghn_reader_handoff COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/reader_handoff.py
    $<TARGET_FILE:ghimera-native>)
  add_test(NAME ghn_control COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_control.py
    $<TARGET_FILE:ghimera-native>)
  add_test(NAME ghn_service_command COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_service_command.py
    $<TARGET_FILE:ghimera-native>)
  if(GHN_PARQUET)
    add_test(NAME ghn_archive_automation COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/archive_automation.py
      $<TARGET_FILE:ghimera-native>)
    add_test(NAME ghn_archive_modes COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/archive_modes.py
      $<TARGET_FILE:ghimera-native>)
    add_test(NAME ghn_archive_volume COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/archive_volume.py
      $<TARGET_FILE:ghimera-native>)
    add_test(NAME ghn_archive_retirement COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/archive_retirement.py
      $<TARGET_FILE:ghimera-native>)
    add_test(NAME ghn_archive COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/archive_trial.py
      $<TARGET_FILE:ghimera-native>)
  else()
    add_test(NAME ghn_archive_absent COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/archive_trial.py
      $<TARGET_FILE:ghimera-native> --without-parquet)
  endif()
  add_test(NAME ghn_portable_import COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/benchmark_archive_import.py
    $<TARGET_FILE:ghimera-native> --rows 3 --plain)
  if(GHN_ZSTD OR GHN_PARQUET)
    add_test(NAME ghn_archive_import_split COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/benchmark_archive_import.py
      $<TARGET_FILE:ghimera-native> --rows 12000 --archive jsonl-zstd --input direct)
  endif()
  if(GHN_PARQUET)
    add_test(NAME ghn_archive_import COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/benchmark_archive_import.py
      $<TARGET_FILE:ghimera-native> --rows 4000 --archive parquet-zstd)
  endif()
  add_test(NAME ghn_portable_examples COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/portable_examples.py
    $<TARGET_FILE:ghimera-native>)
  add_test(NAME ghn_portable_recovery COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/portable_recovery.py
    $<TARGET_FILE:ghimera-native>)
  add_test(NAME ghn_portable_archive COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/portable_archive.py
    $<TARGET_FILE:ghimera-native>)
  add_test(NAME ghn_portable_compaction COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/portable_compaction.py
    $<TARGET_FILE:ghimera-native>)
  add_test(NAME ghn_portable_retention COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/portable_retention.py
    $<TARGET_FILE:ghimera-native>)
  add_test(NAME ghn_portable_research COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/portable_research.py
    $<TARGET_FILE:ghimera-native>)
  add_test(NAME ghn_portable_service COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/portable_service.py
    $<TARGET_FILE:ghimera-native>)
  add_test(NAME ghn_portable_s3 COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/portable_s3.py
    $<TARGET_FILE:ghimera-native>)
  add_test(NAME ghn_portable COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/portable_trial.py
    $<TARGET_FILE:ghimera-native>)
  add_test(NAME ghn_watch_command COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_watch_command.py
    $<TARGET_FILE:ghimera-native>)
  add_test(NAME ghn_golive_api COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_golive_api.py
    $<TARGET_FILE:ghimera-native>)
  # Against the Python version itself; passes with a note where that is not installed.
  add_test(NAME ghn_records_python COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_records_python.py
    $<TARGET_FILE:ghimera-native> $<TARGET_FILE:ghn_tests>)
endif()
endif() # BUILD_TESTING
