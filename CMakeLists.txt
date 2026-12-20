cmake_minimum_required(VERSION 3.20)
project(
    GitHubSim
    VERSION 1.2.0
    LANGUAGES CXX
)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
find_package(
    snodec 7.0.0 REQUIRED
    COMPONENTS http-server-express-tls-in http-server-express-legacy-in
               http-client net-in-stream-tls
)
find_package(snodec-auth 2.3.0 REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(GIT REQUIRED IMPORTED_TARGET libgit2)
pkg_check_modules(YAML REQUIRED IMPORTED_TARGET yaml-0.1)
find_package(OpenSSL REQUIRED)
add_executable(
    githubsim
    src/main.cpp
    src/Repository.cpp
    src/Simulator.cpp
    src/CoreCi.cpp
    src/CoreCiClient.cpp
    src/Http.cpp
    src/OAuth.cpp
)
target_compile_options(githubsim PRIVATE -Wall -Wextra -Wpedantic -Werror)
target_link_libraries(
    githubsim
    PRIVATE snodec::http-server-express-tls-in
            snodec::http-server-express-legacy-in
            snodec::http-client
            snodec::net-in-stream-tls
            snodec-auth::auth-client
            OpenSSL::Crypto
            OpenSSL::SSL
            PkgConfig::GIT
            PkgConfig::YAML
)
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(format)
if(CLANG_FORMAT AND CMAKE_FORMAT)
    add_custom_target(
        format-check
        COMMAND ${CLANG_FORMAT} --dry-run --Werror ${CHECK_CXX_SOURCE_FILES}
        COMMAND ${CMAKE_FORMAT} --check ${CMAKELISTS_TXT_FILES}
    )
endif()
find_program(CLANG_TIDY clang-tidy)
if(CLANG_TIDY)
    file(GLOB ANALYSIS_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
    add_custom_target(
        analyze COMMAND ${CLANG_TIDY} -p ${CMAKE_BINARY_DIR}
                        ${ANALYSIS_SOURCES}
    )
endif()
enable_testing()
foreach(scenario_port IN ITEMS deterministic,20443 snode-failure,20453)
    string(REPLACE "," ";" pair "${scenario_port}")
    list(GET pair 0 scenario)
    list(GET pair 1 port)
    add_test(NAME registry-${scenario}
             COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tests/registry.sh"
                     "${scenario}" "${port}" "${CMAKE_BINARY_DIR}"
    )
    set_tests_properties(registry-${scenario} PROPERTIES TIMEOUT 480)
endforeach()
add_test(NAME registry-restart
         COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tests/registry.sh" deterministic
                 20503 "${CMAKE_BINARY_DIR}" true
)
set_tests_properties(registry-restart PROPERTIES TIMEOUT 480)
foreach(scenario_port IN ITEMS transient,20473 terminal,20483 restore,20493)
    string(REPLACE "," ";" pair "${scenario_port}")
    list(GET pair 0 scenario)
    list(GET pair 1 port)
    add_test(NAME writer-${scenario}
             COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tests/writer.sh"
                     "${scenario}" "${port}" $<TARGET_FILE:githubsim>
    )
    set_tests_properties(writer-${scenario} PROPERTIES TIMEOUT 300)
endforeach()
add_test(NAME workflow-api COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tests/api.sh"
                                   $<TARGET_FILE:githubsim>
)
set_tests_properties(workflow-api PROPERTIES TIMEOUT 35)
