cmake_minimum_required(VERSION 3.20)
project(ai_usage VERSION 0.4.1 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_compile_options(-Wall -Wextra -Werror)

find_package(PkgConfig REQUIRED)
pkg_check_modules(SQLITE3 REQUIRED IMPORTED_TARGET sqlite3)
pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4)
pkg_check_modules(ADWAITA REQUIRED IMPORTED_TARGET libadwaita-1)
pkg_check_modules(YAML REQUIRED IMPORTED_TARGET yaml-0.1)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)
pkg_check_modules(NCURSESW REQUIRED IMPORTED_TARGET ncursesw)
find_package(Threads REQUIRED)

add_library(ai_usage_core STATIC src/core.c src/config.c)
target_include_directories(ai_usage_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(ai_usage_core PUBLIC PkgConfig::SQLITE3 PkgConfig::YAML PkgConfig::CURL Threads::Threads m)

add_executable(ai-usage src/cli.c)
target_link_libraries(ai-usage PRIVATE ai_usage_core)

add_executable(ai-usage-tui src/tui.c src/tui_draw.c src/tui_overview.c src/tui_tables.c)
target_compile_definitions(ai-usage-tui PRIVATE AI_USAGE_VERSION="${PROJECT_VERSION}")
target_link_libraries(ai-usage-tui PRIVATE ai_usage_core PkgConfig::NCURSESW Threads::Threads)

add_executable(ai-usage-gtk src/gtk.c)
target_link_libraries(ai-usage-gtk PRIVATE ai_usage_core PkgConfig::GTK4 PkgConfig::ADWAITA)

enable_testing()
add_executable(test-ai-usage tests/test_core.c)
target_link_libraries(test-ai-usage PRIVATE ai_usage_core ${CMAKE_DL_LIBS})
add_test(NAME core_unit_tests COMMAND test-ai-usage)

add_executable(test-ai-usage-config tests/test_config.c)
target_link_libraries(test-ai-usage-config PRIVATE ai_usage_core)
add_test(NAME config_unit_tests COMMAND test-ai-usage-config)

add_executable(test-ai-usage-tui tests/test_tui.c)
target_link_libraries(test-ai-usage-tui PRIVATE util)
add_library(fake-curl MODULE tests/fake_curl.c)
target_link_libraries(fake-curl PRIVATE PkgConfig::CURL ${CMAKE_DL_LIBS})
add_test(NAME tui_interaction_tests COMMAND test-ai-usage-tui
    $<TARGET_FILE:ai-usage-tui> $<TARGET_FILE:ai-usage> $<TARGET_FILE:fake-curl>)
set_tests_properties(tui_interaction_tests PROPERTIES TIMEOUT 25)
add_test(NAME tui_help COMMAND ai-usage-tui --help)
set_tests_properties(tui_help PROPERTIES PASS_REGULAR_EXPRESSION "Keys: 1-4/Tab")
add_test(NAME tui_invalid_days COMMAND ai-usage-tui --days -1)
add_test(NAME tui_invalid_provider COMMAND ai-usage-tui --provider unknown)
# In a build tree of its own: installing rewrites the tree's manifest and generated files.
add_test(NAME install_relative_prefix COMMAND sh -c "\
    rm -rf relative-prefix && \
    '${CMAKE_COMMAND}' -S '${CMAKE_SOURCE_DIR}' -B relative-prefix/build -G '${CMAKE_GENERATOR}' >/dev/null && \
    cd relative-prefix && '${CMAKE_COMMAND}' --install build --component units --prefix out >/dev/null && \
    grep -q '^ExecStart=\"/' out/share/systemd/user/ai-usage-quota.service && \
    grep -q '^Exec=\"/' out/share/applications/com.riccardo.AiUsage.desktop"
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
    add_test(NAME update_command COMMAND Python3::Interpreter ${CMAKE_SOURCE_DIR}/tests/test_update.py
        ${CMAKE_SOURCE_DIR} $<TARGET_FILE:ai-usage>)
endif()
find_program(CXX_COMPILER NAMES c++ g++ clang++)
if(CXX_COMPILER)
    add_test(NAME header_is_cxx_compatible COMMAND ${CXX_COMPILER} -std=c++17 -x c++ -fsyntax-only
        ${CMAKE_SOURCE_DIR}/include/ai_usage/core.h)
endif()
add_test(NAME cli_invalid_provider COMMAND ai-usage --provider unknown)
add_test(NAME tui_missing_refresh COMMAND ai-usage-tui --refresh)
add_test(NAME tui_redirected_output COMMAND ai-usage-tui)
set_tests_properties(tui_invalid_days tui_invalid_provider tui_missing_refresh
    tui_redirected_output cli_invalid_provider PROPERTIES WILL_FAIL TRUE)

install(TARGETS ai-usage ai-usage-gtk ai-usage-tui RUNTIME DESTINATION bin)
install(FILES assets/com.riccardo.AiUsage.svg DESTINATION share/icons/hicolor/scalable/apps)
install(FILES assets/com.riccardo.AiUsage.png DESTINATION share/icons/hicolor/512x512/apps)
install(FILES assets/com.riccardo.AiUsage.png DESTINATION share/icons/hicolor/256x256/apps)
install(FILES assets/com.riccardo.AiUsage.png DESTINATION share/pixmaps)
set(desktop_install_code [=[
    get_filename_component(AI_USAGE_BIN "${CMAKE_INSTALL_PREFIX}/bin" ABSOLUTE)
    set(AI_USAGE_EXECUTABLE "${AI_USAGE_BIN}/ai-usage-gtk")
    configure_file(
        "@CMAKE_CURRENT_SOURCE_DIR@/assets/com.riccardo.AiUsage.desktop.in"
        "@CMAKE_CURRENT_BINARY_DIR@/com.riccardo.AiUsage.desktop"
        @ONLY
    )
    set(AI_USAGE_CLI "${AI_USAGE_BIN}/ai-usage")
    configure_file(
        "@CMAKE_CURRENT_SOURCE_DIR@/assets/ai-usage-quota.service.in"
        "@CMAKE_CURRENT_BINARY_DIR@/ai-usage-quota.service"
        @ONLY
    )
]=])
string(CONFIGURE "${desktop_install_code}" desktop_install_code @ONLY)
install(CODE "${desktop_install_code}" COMPONENT units)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/com.riccardo.AiUsage.desktop" DESTINATION share/applications COMPONENT units)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/ai-usage-quota.service" assets/ai-usage-quota.timer
    DESTINATION share/systemd/user COMPONENT units)
