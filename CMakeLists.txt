cmake_minimum_required(VERSION 4.5)
project(webdriverclientcpp
    VERSION 1.0.0
    DESCRIPTION "WebDriver Client Library for C++"
    LANGUAGES CXX C)

# =============================================================================
# Library Configuration Options (for library consumers)
# =============================================================================
option(WEBDRIVER_USE_CONAN "Use Conan package manager for dependencies" OFF)
option(WEBDRIVER_USE_BOOST "Enable Boost support for BiDi protocol" ON)
option(WEBDRIVER_BUILD_SHARED "Build shared library instead of static" OFF)
option(WEBDRIVER_HEADER_ONLY "Build as header-only library" OFF)
option(WEBDRIVER_USE_NLOHMANN_JSON "Find nlohmann_json through its CMake package" OFF)

# =============================================================================
# Development Options (only when building standalone, not as subproject)
# =============================================================================
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    set(WEBDRIVER_STANDALONE_BUILD ON)
else()
    set(WEBDRIVER_STANDALONE_BUILD OFF)
endif()

option(WEBDRIVER_BUILD_EXAMPLES "Build example executables" ${WEBDRIVER_STANDALONE_BUILD})
option(WEBDRIVER_BUILD_TESTS "Build and run tests" ${WEBDRIVER_STANDALONE_BUILD})
option(WEBDRIVER_ENABLE_SANITIZERS "Enable sanitizers in debug builds" ${WEBDRIVER_STANDALONE_BUILD})
set(WEBDRIVER_SANITIZERS "address,undefined,leak" CACHE STRING
    "Comma-separated sanitizers for Debug builds (use thread separately)")
option(WEBDRIVER_ENABLE_WARNINGS_AS_ERRORS "Treat warnings as errors" ${WEBDRIVER_STANDALONE_BUILD})
option(WEBDRIVER_STRIP_LOG_LOCATION "Strip source location from logs" OFF)

# Require native thread primitives and kernel wait primitives (timers, io
# context, thread pool). When ON a preprocessor macro is defined so
# consumer code and headers can static-assert or document assumptions.
option(WEBDRIVER_REQUIRE_THREAD_PRIMITIVES "Require native thread primitives (io_context, thread_pool, steady_timer)" ON)
if(WEBDRIVER_REQUIRE_THREAD_PRIMITIVES)
    add_compile_definitions(WEBDRIVER_REQUIRE_THREAD_PRIMITIVES=1)
endif()

# =============================================================================
# C++ Standard and Compiler Settings
# =============================================================================
# Prefer C++23 when BiDi (Boost) support is enabled to allow coroutines, std::print
# and other C++23 ergonomics; otherwise keep C++20 for maximum compatibility.
if(WEBDRIVER_USE_BOOST)
    # If Boost/BiDi requested, prefer C++23
    set(CMAKE_CXX_STANDARD 23)
else()
    set(CMAKE_CXX_STANDARD 20)
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)  # Use standard C++, not GNU extensions by default

if(WEBDRIVER_STANDALONE_BUILD)
    set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
endif()

# =============================================================================
# Dependency Management
# =============================================================================
set(WEBDRIVER_REQUIRED_LIBS)
set(WEBDRIVER_OPTIONAL_LIBS)
# Boost.System is header-only and no longer ships a separate library since 1.89.
set(WEBDRIVER_BOOST_COMPONENTS thread json url)


# Conan setup (optional)
if(WEBDRIVER_USE_CONAN)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cmake/conan.cmake")
        include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/conan.cmake)

        conan_cmake_autodetect(CONAN_SETTINGS)
        conan_cmake_run(CONANFILE conanfile.txt
                        BASIC_SETUP CMAKE_TARGETS
                        BUILD missing
                        SETTINGS ${CONAN_SETTINGS}
                        ENV "CXXFLAGS=-fdata-sections -ffunction-sections"
                        ENV "CFLAGS=-fdata-sections -ffunction-sections")

        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS conanfile.txt)

        if(EXISTS "${CMAKE_BINARY_DIR}/conanbuildinfo.cmake")
            include(${CMAKE_BINARY_DIR}/conanbuildinfo.cmake)
            conan_basic_setup()
            message(STATUS "CONAN_LIBS: ${CONAN_LIBS}")
            set(WEBDRIVER_CONAN_AVAILABLE ON)
            list(APPEND WEBDRIVER_REQUIRED_LIBS ${CONAN_LIBS})
        else()
            message(WARNING "Conan setup failed, falling back to system packages")
            set(WEBDRIVER_USE_CONAN OFF)
        endif()
    else()
        message(WARNING "Conan cmake file not found, falling back to system packages")
        set(WEBDRIVER_USE_CONAN OFF)
    endif()
endif()

# System packages fallback
if(NOT WEBDRIVER_USE_CONAN)
    # Essential dependencies
    find_package(CURL REQUIRED)
    list(APPEND WEBDRIVER_REQUIRED_LIBS CURL::libcurl)

    # Optional: Boost for BiDi protocol
    if(WEBDRIVER_USE_BOOST)
        # Handle modern CMake Boost policy
        if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.30)
            cmake_policy(SET CMP0167 NEW)
        endif()

        find_package(Boost COMPONENTS ${WEBDRIVER_BOOST_COMPONENTS} QUIET)
        if(Boost_FOUND)
            list(APPEND WEBDRIVER_OPTIONAL_LIBS
                Boost::thread Boost::json Boost::url)
            # Try to find coroutine component (C++20 feature)
            find_package(Boost COMPONENTS coroutine QUIET)
            if(TARGET Boost::coroutine)
                list(APPEND WEBDRIVER_BOOST_COMPONENTS coroutine)
                list(APPEND WEBDRIVER_OPTIONAL_LIBS Boost::coroutine)
            endif()
            set(WEBDRIVER_BOOST_AVAILABLE ON)
            message(STATUS "Boost found - BiDi protocol support enabled")
        else()
            message(STATUS "Boost not found - BiDi protocol support disabled")
            set(WEBDRIVER_USE_BOOST OFF)
        endif()
    endif()

    # Classic can also use nlohmann/json.hpp from the standard include paths.
    if(WEBDRIVER_USE_NLOHMANN_JSON)
        find_package(nlohmann_json QUIET)
        if(nlohmann_json_FOUND)
            list(APPEND WEBDRIVER_OPTIONAL_LIBS nlohmann_json::nlohmann_json)
            set(WEBDRIVER_NLOHMANN_AVAILABLE ON)
            message(STATUS "nlohmann_json CMake package found")
        else()
            message(STATUS "nlohmann_json CMake package not found - using the compiler include paths")
            set(WEBDRIVER_USE_NLOHMANN_JSON OFF)
        endif()
    endif()
endif()

# =============================================================================
# Compiler-Specific Flags (Professional Configuration)
# =============================================================================
function(configure_compiler_flags target_name)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(${target_name} PRIVATE
            # Core warnings (NASA P10 + C++ Core Guidelines)
            -Wall -Wextra -Wpedantic
            -Wformat-security -Wconversion -Wsign-conversion
            -Wshadow -Wnon-virtual-dtor -Wold-style-cast
            -Wcast-align -Wunused -Woverloaded-virtual
            -Wpedantic -Wmisleading-indentation -Wduplicated-cond
            -Wduplicated-branches -Wlogical-op -Wnull-dereference
            -Wuseless-cast -Wdouble-promotion -Wformat=2

            # Security hardening
            -fstack-protector-strong -D_FORTIFY_SOURCE=2

            # Performance optimizations
            -fdata-sections -ffunction-sections
        )

        if(WEBDRIVER_ENABLE_WARNINGS_AS_ERRORS)
            target_compile_options(${target_name} PRIVATE -Werror)
        endif()

    elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        target_compile_options(${target_name} PRIVATE
            # Comprehensive warnings
            -Wall -Wextra -Wpedantic -Wmost
            -Wconversion -Wsign-conversion -Wshadow
            -Wnon-virtual-dtor -Wold-style-cast -Wcast-align
            -Wunused -Woverloaded-virtual -Wpedantic
            -Wmisleading-indentation
            -Wnull-dereference -Wdouble-promotion
            -Wno-unused-private-field

            # Clang-specific safety
            -Wthread-safety -Wthread-safety-beta

            # Disable noisy warnings for library use
            -Wno-c++98-compat -Wno-c++98-compat-pedantic
            -Wno-padded -Wno-global-constructors
            -Wno-exit-time-destructors -Wno-weak-vtables
            -Wno-documentation -Wno-documentation-unknown-command

            # Security hardening
            -fstack-protector-strong -D_FORTIFY_SOURCE=2

            # Performance optimizations
            -fdata-sections -ffunction-sections
        )

        if(WEBDRIVER_ENABLE_WARNINGS_AS_ERRORS)
            target_compile_options(${target_name} PRIVATE -Werror)
        endif()

    elseif(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
        target_compile_options(${target_name} PRIVATE
            /W4          # High warning level
            /permissive- # Strict conformance
            /Zc:__cplusplus # Correct __cplusplus macro
            /utf-8       # UTF-8 source and execution charset
        )

        if(WEBDRIVER_ENABLE_WARNINGS_AS_ERRORS)
            target_compile_options(${target_name} PRIVATE /WX)
        endif()

        target_compile_definitions(${target_name} PRIVATE
            _CRT_SECURE_NO_WARNINGS
            NOMINMAX
            WIN32_LEAN_AND_MEAN
        )
    endif()
endfunction()

# =============================================================================
# Sanitizers Configuration (Debug builds only)
# =============================================================================
function(configure_sanitizers target_name)
    if(WEBDRIVER_ENABLE_SANITIZERS AND CMAKE_BUILD_TYPE STREQUAL "Debug")
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
            target_compile_options(${target_name} PRIVATE
                -fno-omit-frame-pointer
                "-fsanitize=${WEBDRIVER_SANITIZERS}"
                -g
            )

            target_link_options(${target_name} PRIVATE
                -fno-omit-frame-pointer
                "-fsanitize=${WEBDRIVER_SANITIZERS}"
            )
        endif()
    endif()
endfunction()

# =============================================================================
# Feature Detection and Preprocessor Definitions
# =============================================================================
function(configure_feature_macros target_name)
    target_compile_definitions(${target_name} PRIVATE
        CURRENT_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    )

    if(WEBDRIVER_STRIP_LOG_LOCATION)
        target_compile_definitions(${target_name} PUBLIC WEBDRIVER_STRIP_LOG_LOCATION=1)
    endif()

    if(WEBDRIVER_BOOST_AVAILABLE)
        target_compile_definitions(${target_name} PUBLIC WEBDRIVER_HAS_BOOST=1)
    endif()

    if(WEBDRIVER_CONAN_AVAILABLE)
        target_compile_definitions(${target_name} PUBLIC WEBDRIVER_HAS_CONAN=1)
    endif()

    if(WEBDRIVER_NLOHMANN_AVAILABLE)
        target_compile_definitions(${target_name} PUBLIC WEBDRIVER_HAS_NLOHMANN_JSON=1)
    endif()
endfunction()

# =============================================================================
# Library Target Creation
# =============================================================================

# Collect source files (excluding examples)
file(GLOB_RECURSE WEBDRIVER_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER WEBDRIVER_SOURCES EXCLUDE REGEX "main\\.cpp$")

# Create library target
if(WEBDRIVER_BUILD_SHARED)
    add_library(webdriverclientcpp SHARED ${WEBDRIVER_SOURCES})
    set_target_properties(webdriverclientcpp PROPERTIES
        VERSION ${PROJECT_VERSION}
        SOVERSION ${PROJECT_VERSION_MAJOR}
    )
else()
    add_library(webdriverclientcpp STATIC ${WEBDRIVER_SOURCES})
endif()

# Use the toolchain module when it ships a manifest. Otherwise provide the
# bundled libstdc++ interface through CMake's standard-library module support.
if(CMAKE_CXX_COMPILER_IMPORT_STD_ERROR_MESSAGE MATCHES "libstdc\\+\\+\\.modules\\.json"
   AND NOT CMAKE_CXX_STDLIB_MODULES_JSON)
    set(WEBDRIVER_BUNDLED_STD ON)
    set(CMAKE_CXX_STDLIB_MODULES_JSON
        "${CMAKE_CURRENT_BINARY_DIR}/std_modules/libstdc++.modules.json")
    set(CMAKE_CXX_COMPILER_IMPORT_STD_ERROR_MESSAGE "")
    set(WEBDRIVER_STD_ABI_OPTION "")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set(WEBDRIVER_STD_ABI_OPTION ", \"-D_FILE_OFFSET_BITS=64\"")
    endif()
    configure_file(cmake/libstdc++.modules.json.in "${CMAKE_CXX_STDLIB_MODULES_JSON}" @ONLY)
    configure_file(cmake/std.cppm "${CMAKE_CURRENT_BINARY_DIR}/std_modules/std.cppm" COPYONLY)

    # CMake builds the manifest entry as a BMI only. Compile its initializer
    # into the library so that importing translation units can link it.
    add_library(webdriver_std_initializer OBJECT cmake/std.cppm)
    set_target_properties(webdriver_std_initializer PROPERTIES
        CXX_SCAN_FOR_MODULES OFF
        POSITION_INDEPENDENT_CODE ON)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        target_compile_options(webdriver_std_initializer PRIVATE
            "SHELL:-x c++" -Wno-reserved-module-identifier)
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_compile_definitions(webdriver_std_initializer PRIVATE _FILE_OFFSET_BITS=64)
    endif()
    target_link_libraries(webdriver_std_initializer PRIVATE ${WEBDRIVER_REQUIRED_LIBS})
    target_sources(webdriverclientcpp PRIVATE $<TARGET_OBJECTS:webdriver_std_initializer>)
endif()

target_sources(webdriverclientcpp PUBLIC
    FILE_SET webdriver_modules TYPE CXX_MODULES
    BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/src/modules"
    FILES
        src/modules/webdriverclient.cppm
        src/modules/webdriverclient.metrics.cppm
        src/modules/webdriverclient.strings.cppm
        src/modules/webdriverclient.pool_vec.cppm
        src/modules/webdriverclient.bidi.subscriptions.cppm
        src/modules/webdriverclient.asyncx.cppm
        src/modules/webdriverclient.bidi.resilience.cppm
        src/modules/webdriverclient.bidi.ids.cppm
        src/modules/webdriverclient.bidi.message_types.cppm
        src/modules/webdriverclient.bidi.core.cppm
        src/modules/webdriverclient.bidi.automation_session.cppm
        src/modules/webdriverclient.bidi.automation_session_builder.cppm
        src/modules/webdriverclient.bidi.automation_session_config.cppm
        src/modules/webdriverclient.bidi.client.cppm
        src/modules/webdriverclient.bidi.connection_builder.cppm
        src/modules/webdriverclient.bidi.guards.cppm
        src/modules/webdriverclient.bidi.network_intercept_handler.cppm
        src/modules/webdriverclient.bidi.session_guard.cppm
        src/modules/webdriverclient.bidi.user_prompt_handler.cppm
        src/modules/webdriverclient.bidi.io_context_runner.cppm
        src/modules/webdriverclient.bidi.session_threaded.cppm
        src/modules/webdriverclient.bidi.threading.cppm
        src/modules/webdriverclient.bidi.script.eval.cppm
        src/modules/webdriverclient.bidi.script.extraction.cppm
        src/modules/webdriverclient.bidi.script.function_wrapper.cppm
        src/modules/webdriverclient.bidi.script.marshalling.cppm
        src/modules/webdriverclient.bidi.commands.cppm
        src/modules/webdriverclient.bidi.commands.browsing_context.cppm
        src/modules/webdriverclient.bidi.commands.log.cppm
        src/modules/webdriverclient.bidi.commands.network.cppm
        src/modules/webdriverclient.bidi.commands.script.cppm
        src/modules/webdriverclient.bidi.commands.session.cppm
        src/modules/webdriverclient.bidi.commands.util.cppm
        src/modules/webdriverclient.bidi.types.cppm
        src/modules/webdriverclient.bidi.types.browser.cppm
        src/modules/webdriverclient.bidi.types.browsing_context.cppm
        src/modules/webdriverclient.bidi.types.core.cppm
        src/modules/webdriverclient.bidi.types.log.cppm
        src/modules/webdriverclient.bidi.types.network.cppm
        src/modules/webdriverclient.bidi.types.script.cppm
        src/modules/webdriverclient.bidi.types.session.cppm
        src/modules/webdriverclient.bidi.types.storage.cppm
        src/modules/webdriverclient.classic.cppm
        src/modules/webdriverclient.thread_pool.cppm
        src/modules/webdriverclient.http.curl.cppm
        src/modules/webdriverclient.deps.boost.cppm
        src/modules/webdriverclient.logging.cppm
)

if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    # Boost's template instantiations need declarations that Clang omits
    # from reduced BMIs. Keep the option in the installed module metadata.
    target_compile_options(webdriverclientcpp PRIVATE -fno-modules-reduced-bmi)
endif()

# Configure library
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(webdriverclientcpp PUBLIC _FILE_OFFSET_BITS=64)
endif()
target_compile_features(webdriverclientcpp PUBLIC cxx_std_${CMAKE_CXX_STANDARD})
# Link dependencies
# (inserindo SYSTEM include dirs para reduzir warnings de terceiros)
foreach(_dep IN LISTS WEBDRIVER_REQUIRED_LIBS WEBDRIVER_OPTIONAL_LIBS)
    if(TARGET ${_dep})
        get_target_property(_inc_dirs ${_dep} INTERFACE_INCLUDE_DIRECTORIES)
        if(_inc_dirs)
            # Adiciona cada include como SYSTEM
            foreach(_dir IN LISTS _inc_dirs)
                if(EXISTS "${_dir}")
                    target_include_directories(webdriverclientcpp SYSTEM PUBLIC $<BUILD_INTERFACE:${_dir}>)
                endif()
            endforeach()
        endif()
    endif()
endforeach()

# Link dependencies
target_link_libraries(webdriverclientcpp
    PUBLIC ${WEBDRIVER_REQUIRED_LIBS}
    PRIVATE ${WEBDRIVER_OPTIONAL_LIBS}
)

# Apply compiler flags and sanitizers
configure_compiler_flags(webdriverclientcpp)
configure_sanitizers(webdriverclientcpp)
configure_feature_macros(webdriverclientcpp)

# Create alias for subproject usage
add_library(WebDriverClient::webdriverclientcpp ALIAS webdriverclientcpp)

# =============================================================================
# Example Executable (optional)
# =============================================================================
if(WEBDRIVER_BUILD_EXAMPLES)
    function(add_webdriver_example target source)
        add_executable(${target} ${source})
        target_link_libraries(${target} PRIVATE webdriverclientcpp)
        configure_compiler_flags(${target})
        configure_sanitizers(${target})
    endfunction()

    add_executable(webdriverclientcpp_example "src/main.cpp")
    target_link_libraries(webdriverclientcpp_example
        PRIVATE webdriverclientcpp
    )
    configure_compiler_flags(webdriverclientcpp_example)
    configure_sanitizers(webdriverclientcpp_example)

    # BiDi integration demo (requires Boost)
    if(WEBDRIVER_USE_BOOST)
        add_webdriver_example(example_automation_session_minimal
                              "examples/flow/example_automation_session_minimal.cpp")
        add_webdriver_example(example_bidi_flow_minimal
                              "examples/flow/example_bidi_flow_minimal.cpp")
        add_webdriver_example(example_bidi_flow_production
                              "examples/flow/example_bidi_flow_production.cpp")
        add_webdriver_example(example_bidi_flow_script_exception
                              "examples/flow/example_bidi_flow_script_exception.cpp")
        add_webdriver_example(example_log_monitoring
                              "examples/flow/example_log_monitoring.cpp")

        add_webdriver_example(example_multithreaded_basic
                              "examples/threading/example_multithreaded_basic.cpp")
        add_webdriver_example(example_multithreaded_cpu_pool
                              "examples/threading/example_multithreaded_cpu_pool.cpp")

        add_webdriver_example(example_scraping_patterns
                              "examples/scraping/real_world_scraping_patterns.cpp")
        add_webdriver_example(example_spa_and_lazy_loading
                              "examples/scraping/spa_and_lazy_loading.cpp")
    endif()
endif()

# =============================================================================
# Testing Configuration (optional)
# =============================================================================
if(WEBDRIVER_BUILD_TESTS)
    include(CTest)
    enable_testing()
    find_package(GTest REQUIRED)
    add_subdirectory(tests)
endif()

# =============================================================================
# Installation and Export (for library consumers)
# =============================================================================
if(WEBDRIVER_STANDALONE_BUILD)
    include(GNUInstallDirs)

    # Install library
    install(TARGETS webdriverclientcpp
        EXPORT WebDriverClientTargets
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        FILE_SET webdriver_modules DESTINATION ${CMAKE_INSTALL_DATADIR}/WebDriverClient/modules
    )

    if(WEBDRIVER_BUNDLED_STD)
        install(FILES cmake/std.cppm "${CMAKE_CXX_STDLIB_MODULES_JSON}"
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/WebDriverClient/std_modules)
        install(FILES cmake/licenses/COPYING3 cmake/licenses/COPYING.RUNTIME
            DESTINATION ${CMAKE_INSTALL_DATADIR}/WebDriverClient/licenses)
    endif()

    # Install CMake config files
    install(EXPORT WebDriverClientTargets
        FILE WebDriverClientTargets.cmake
        NAMESPACE WebDriverClient::
        CXX_MODULES_DIRECTORY CxxModules
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/WebDriverClient
    )

    # Create config file
    include(CMakePackageConfigHelpers)
    configure_package_config_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/WebDriverClientConfig.cmake.in"
        "${CMAKE_CURRENT_BINARY_DIR}/WebDriverClientConfig.cmake"
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/WebDriverClient
    )

    write_basic_package_version_file(
        "${CMAKE_CURRENT_BINARY_DIR}/WebDriverClientConfigVersion.cmake"
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMajorVersion
    )

    install(FILES
        "${CMAKE_CURRENT_BINARY_DIR}/WebDriverClientConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/WebDriverClientConfigVersion.cmake"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/WebDriverClient
    )
endif()
