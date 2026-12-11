# Tests executable
file(GLOB TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp")
add_executable(webdriverclientcpp_tests ${TEST_SOURCES})

# Link with the main library (which handles all dependencies internally)
target_link_libraries(webdriverclientcpp_tests
    PRIVATE
        webdriverclientcpp
        GTest::GTest
        GTest::Main
)

target_compile_definitions(webdriverclientcpp_tests PRIVATE GTEST_LANG_CXX11=1)
target_compile_definitions(webdriverclientcpp_tests PRIVATE BIDI_TESTING=1)

# Apply the same compiler flags as the library
configure_compiler_flags(webdriverclientcpp_tests)
configure_sanitizers(webdriverclientcpp_tests)

# Keep a single binary and partition discovery by the suites that require
# ChromeDriver. Loopback transport tests run with the browser-free tests.
string(JOIN ":" browser_test_filter
    "AutomationSessionIntegration.*"
    "BiDiClientScriptTest.*"
    "ExecuteScriptIntegration.*"
    "NetworkInterceptBiDiTest.*"
    "NetworkInterceptEnhancedTest.*"
    "SimpleTests.*"
)

gtest_discover_tests(webdriverclientcpp_tests
    TEST_FILTER "-${browser_test_filter}"
    DISCOVERY_MODE PRE_TEST
    PROPERTIES LABELS unit TIMEOUT 60
)
gtest_discover_tests(webdriverclientcpp_tests
    TEST_FILTER "${browser_test_filter}"
    DISCOVERY_MODE PRE_TEST
    PROPERTIES LABELS browser TIMEOUT 90 RESOURCE_LOCK chromedriver
)
