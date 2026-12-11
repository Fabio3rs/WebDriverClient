#pragma once

#include "bidi/automation_session_config.hpp"
#include "bidi/client.hpp"
#include "bidi/connection_builder.hpp"
#include "bidi/guards.hpp"
#include "bidi/io_context_runner.hpp"
#include "bidi/network_intercept_handler.hpp"
#include "bidi/script/extraction.hpp"
#include "bidi/script/function_wrapper.hpp"
#include "bidi/script_eval.hpp"
#include <atomic>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/json/object.hpp>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <memory>
#include <source_location>
#include <stdexcept>
#include <string>
#include <string_view>

namespace bidi {

/** Selector strategy used by AutomationSession::wait_for_element(). */
enum class ElementSelectorType : std::uint8_t { css, xpath };

// Forward declaration for network configuration helper
struct NetworkConfiguration;
struct NetworkInterceptConfig;

/**
 * @brief Build NetworkInterceptConfig from NetworkConfiguration
 *
 * Converts AutomationSession's network configuration to NetworkInterceptHandler
 * configuration, applying convenience features and validation.
 *
 * @param net_config Source configuration from AutomationSessionConfig
 * @param context_id Browsing context ID to filter intercepts
 * @return Expected NetworkInterceptConfig or error string
 */
[[nodiscard]] auto
build_network_intercept_config(const NetworkConfiguration &net_config,
                               std::string_view context_id)
    -> std::expected<NetworkInterceptConfig, std::string>;

/**
 * @brief High-level automation session facade for simplified WebDriver BiDi
 * usage
 *
 * Provides a simplified API for common browser automation tasks with:
 * - Blocking setup (start()) - acceptable for one-time initialization
 * - Async operations (navigate, evaluate) - natural to BiDi protocol
 * - Workflow runner (run()) - hides io_context + co_spawn boilerplate
 * - Automatic context management
 *
 * **ARCHITECTURAL DESIGN: Hybrid Blocking + Async**
 *
 * The hybrid nature of AutomationSession (blocking start(), async run()) is
 * INTENTIONAL and represents a deliberate architectural tradeoff.
 *
 * **Design Alternatives Considered:**
 *
 * - **Alternative 1 (Rejected)**: Fully Blocking API
 *   - PRO: Simple mental model, straightforward sequencing
 *   - CON: Blocks thread during I/O operations (unacceptable for servers)
 *   - CON: Poor resource utilization, cannot handle concurrent operations
 *   - Example: `client.navigate(url)` blocks until complete
 *
 * - **Alternative 2 (Rejected)**: Fully Async API
 *   - PRO: Maximum throughput, non-blocking I/O
 *   - PRO: Aligns with BiDi's inherently async protocol
 *   - CON: Boilerplate burden for simple scripts (co_await everywhere)
 *   - CON: Steep learning curve for coroutine concepts
 *   - Example: `co_await session.start()` adds cognitive load
 *
 * - **Selected (Current)**: Hybrid Approach
 *   - start(): Blocking (one-time HTTP handshake bootstrap)
 *     - Rationale: Setup happens once, simplifies initialization code
 *     - Typical latency: 1-2 seconds (acceptable for startup)
 *   - run(): Async (naturally async workflow orchestration)
 *     - Rationale: Navigation, evaluation are inherently I/O-bound
 *     - Allows concurrent operations via coroutine composition
 *   - Sweet spot: Balances simplicity for 80% use cases with power for
 * advanced scenarios
 *
 * **Architectural Benefits:**
 * - Zero learning curve for basic scripts (no coroutines in main())
 * - Full async power available when needed (via run() workflow)
 * - Escape hatches for experts (client(), get_io_context())
 * - Clean separation: setup (sync) vs operations (async)
 *
 * For detailed design rationale, see @ref
 * docs/automation_session_architecture_review.md
 *
 * **Key Benefits:**
 * - 85% boilerplate reduction for common cases
 * - Intuitive API: start() → run(workflow)
 * - Escape hatches for advanced users (client(), get_io_context())
 * - Pure composition (zero new dependencies)
 * - Cleanup guarantees with exception safety (RAII)
 *
 * @example
 * @code
 * int main() {
 *     auto session = bidi::AutomationSession::start();  // Blocks until ready
 *
 *     return session.run([&]() -> boost::asio::awaitable<int> {
 *         co_await session.navigate("https://example.com")();
 *         auto title = co_await session.get_title()();
 *         std::cout << "Title: " << title << "\n";
 *         co_return 0;
 *     });
 * }
 * @endcode
 *
 * @see automation_session.hpp Lifecycle management
 * @see automation_session_architecture_review.md Architecture decisions
 * @see AWAIT_PENDING_OPERATIONS_DESIGN.md Exception handling guarantees
 */
class AutomationSession {
  public:
    /**
     * @brief Create and start an automation session (BLOCKING)
     *
     * **ARCHITECTURE**: This is the ONLY blocking entry point by design.
     * Rationale: Guarantees AutomationSession always has valid state.
     *
     * **Two-Phase Initialization Strategy:**
     *
     * 1. **Phase 0 (Blocking, happens in this method)**:
     *    - Spawns background thread with io_context
     *    - Performs HTTP handshake with WebDriver server
     *    - Obtains WebSocket URL but DEFERS actual connection
     *    - Returns with websocket_url_ populated (WebSocket not connected yet)
     *    - Typical latency: 1-2 seconds
     *
     * 2. **Phase 1 (Async, happens inside run())**:
     *    - Connects BiDi WebSocket (co_await)
     *    - Creates default browsing context (co_await)
     *    - Initializes client_guard_ to manage BiDi resources
     *
     * **Why Deferred WebSocket Connection?**
     *
     * This design decision addresses several critical concerns:
     *
     * - **Latency reduction**: Avoids 2-3s I/O blocking on main thread
     *   - HTTP handshake (Phase 0): ~1s
     *   - WebSocket + context creation (Phase 1): ~2s
     *   - Sequential blocking would be ~3s total
     *   - Deferred connection spreads latency across start() and run()
     *
     * - **Reusability**: Enables multiple run() invocations
     *   - run() can be called multiple times on same session
     *   - Each run() performs fresh WebSocket connect if needed
     *   - Supports workflow restart patterns
     *
     * - **Flexibility**: User controls when connection happens
     *   - start() returns immediately with valid session
     *   - Connection deferred until first run() call
     *   - Allows configuration between start() and run()
     *
     * - **Error recovery**: Phase 1 failure doesn't abort program
     *   - start() exceptions are fatal (bad WebDriver URL, etc.)
     *   - run() exceptions are recoverable (network glitch, timeout)
     *   - Separation enables better error handling strategies
     *
     * @param webdriver_url WebDriver server URL (default: localhost:9515)
     * @param headless Headless browser mode (default: true)
     * @return AutomationSession in "ready for run()" state
     *
     * @throws std::runtime_error If Phase 0 fails:
     *   - HTTP connection to WebDriver fails
     *   - WebDriver returns invalid status
     *   - Background thread initialization fails
     *   - These are fatal errors (cannot proceed)
     *
     * @note Phase 1 failures are captured in run() and rethrown
     * @note start() is blocking, but run() is fully asynchronous
     * @note Sequential run() calls reuse the BiDi connection until cleanup or
     * failure.
     *
     * @see run() for async workflow continuation
     * @see IoContextRunner for thread lifecycle management
     * @see SessionGuard for HTTP cleanup
     */
    [[nodiscard]] static auto
    start(std::string_view webdriver_url = "http://localhost:9515",
          bool headless = true) -> AutomationSession;

    /**
     * @brief Create and start an automation session with full configuration
     * (BLOCKING)
     *
     * Enhanced version of start() that accepts AutomationSessionConfig for
     * extensive customization. Provides access to all Phase 1 (P0) features:
     * - Script preload configuration
     * - Viewport and screenshot settings
     * - Auto-subscriptions for events
     * - Custom timeouts and retry policies
     *
     * **Initialization remains 2-phase** (same as basic start()):
     * - Phase 0 (Blocking): HTTP handshake, background thread setup
     * - Phase 1 (Async in run()): WebSocket connect, context creation, **config
     * application**
     *
     * **Configuration Application Timeline**:
     * - Phase 0: Browser args, headless mode applied to ChromeDriver launch
     * - Phase 1: Preload scripts, viewport, subscriptions applied after
     * WebSocket connect
     *
     * @param config Complete session configuration (AutomationSessionConfig)
     * @return AutomationSession in state "pronto para run()"
     *
     * @throws std::runtime_error Se falhar na Fase 0 (same as basic start())
     *
     * @example Basic configuration
     * @code
     * auto config = AutomationSessionConfig{
     *     .webdriver_url = "http://localhost:9515",
     *     .headless = true
     * };
     * auto session = AutomationSession::start(config);
     * @endcode
     *
     * @example Advanced P0 configuration
     * @code
     * auto config = AutomationSessionConfig{
     *     .script = {
     *         .preload_scripts = {{
     *             .function_declaration = "window.testHelpers = { ... };"
     *         }}
     *     },
     *     .browsing_context = {
     *         .default_viewport = ViewportConfig{1920, 1080},
     *         .auto_subscribe_navigation_events = true
     *     }
     * };
     * auto session = AutomationSession::start(config);
     * @endcode
     *
     * @note Prefer AutomationSessionBuilder for fluent API style
     * @see AutomationSessionBuilder for fluent configuration
     * @see run() for async workflow continuation
     */
    [[nodiscard]] static auto start(const AutomationSessionConfig &config)
        -> AutomationSession;

    /**
     * @brief Navigate to URL in the default context (ASYNC)
     *
     * **Expected Timing by ReadinessState** (performance characteristics):
     * - none: 10-100ms (navigation initiated, not waiting for load)
     * - interactive: 100ms-5s (DOMContentLoaded event fired)
     * - complete: 500ms-30s (all resources loaded, window.onload fired)
     *
     * These timings guide timeout configuration and readiness selection.
     *
     * **Lazy Evaluation**: Operation only triggers when co_await is invoked.
     *
     * @param url Target URL to navigate to
     * @param wait Readiness state to wait for (default: complete)
     *             **Readiness State Semantics:**
     *             - none: Return immediately after navigation starts
     *               Use case: Fire-and-forget navigation, custom wait logic
     *             - interactive: Wait for DOM ready (DOMContentLoaded)
     *               Use case: Interact with DOM before images/scripts finish
     *             - complete: Wait for full page load (window.onload)
     *               Use case: Ensure all resources loaded (default behavior)
     * @param loc Source location for debugging (captured for GDB inspection)
     * @return Task<std::string> - Navigation ID (lazy, must co_await)
     *
     * @throws std::runtime_error If navigation fails:
     *   - Timeout waiting for ReadinessState
     *   - Invalid URL format
     *   - Browsing context closed or destroyed
     *   - Network error during navigation
     *
     * @example Default navigation (complete) - Wait for everything
     * @code
     * auto nav_id = co_await session.navigate("https://example.com");
     * // Waits for full page load including images, scripts, stylesheets
     * // Typical latency: 500ms-30s depending on page complexity
     * @endcode
     *
     * @example Fast navigation (interactive) - Wait for DOM only
     * @code
     * using namespace bidi::commands::browsing_context;
     * auto nav_id = co_await session.navigate(
     *     "https://example.com",
     *     ReadinessState::interactive
     * );
     * // Can interact with DOM before all resources finish loading
     * // Typical latency: 100ms-5s, much faster for heavy pages
     * @endcode
     */
    [[nodiscard]] auto
    navigate(std::string_view url,
             const std::source_location &loc = std::source_location::current())
        -> Task<std::string>;

    [[nodiscard]] auto
    navigate(std::string_view url,
             commands::browsing_context::ReadinessState wait,
             const std::source_location &loc = std::source_location::current())
        -> Task<std::string>;

    /**
     * @brief Evaluate JavaScript expression - LOW-LEVEL API (ADVANCED)
     *
     * Returns raw BiDi JSON response. **Most users should use
     * evaluate_as<T>()** for type-safe extraction instead.
     *
     * **When to use this API:**
     * - You need access to full BiDi response structure
     * - You're building custom extraction logic
     * - You need metadata beyond the result value
     *
     * **Recommended alternatives:**
     * - `evaluate_as<T>(expr)` - Type-safe extraction
     * - `evaluate_as_or<T>(expr, fallback)` - With fallback value
     * - `evaluate_outcome(expr)` - Policy-aware with exception details
     *
     * @param expression JavaScript code to evaluate
     * @param loc Source location for debugging
     * @return Task<boost::json::object> - Raw BiDi evaluation result (lazy,
     * awaitable)
     *
     * @example Advanced: Inspecting full response structure
     * @code
     * auto result = co_await session.evaluate("document.title");
     * if (result.contains("type")) {
     *     std::string result_type = result.at("type").as_string();
     *     // Custom logic based on type
     * }
     * @endcode
     *
     * @example Recommended: Use type-safe API instead
     * @code
     * // BETTER: Type-safe, no manual JSON parsing
     * auto title = co_await session.evaluate_as<std::string>("document.title");
     * @endcode
     *
     * @see evaluate_as<T>() for type-safe alternative
     * @see evaluate_outcome() for policy-aware evaluation
     * @note This is an escape hatch for advanced users. Prefer type-safe APIs.
     */
    [[nodiscard]] auto
    evaluate(std::string_view expression,
             const std::source_location &loc = std::source_location::current())
        -> Task<boost::json::object>;

    /**
     * @brief Get page title (convenience wrapper for evaluate) (ASYNC)
     *
     * @param loc Source location for debugging
     * @return Task<std::string> - Page title (lazy, awaitable)
     *
     * @example
     * @code
     * auto title = co_await session.get_title();
     * @endcode
     */
    [[nodiscard]] auto
    get_title(const std::source_location &loc = std::source_location::current())
        -> Task<std::string>;

    /**
     * @brief Get current URL (convenience wrapper for evaluate) (ASYNC)
     *
     * @param loc Source location for debugging
     * @return Task<std::string> - Current URL (lazy, awaitable)
     */
    [[nodiscard]] auto
    get_url(const std::source_location &loc = std::source_location::current())
        -> Task<std::string>;

    /**
     * @brief Wait until an element exists in the default browsing context
     *
     * Uses a browser-side MutationObserver, so waiting does not poll either
     * the browser or the client. The operation completes immediately when the
     * element already exists and returns false when the timeout expires.
     * Cancellation disconnects the browser observer. Invalid selectors and
     * script or transport failures remain errors.
     *
     * @param selector CSS selector or XPath expression
     * @param timeout Maximum browser-side wait duration
     * @param type Selector strategy (CSS by default)
     * @param loc Source location for diagnostics
     * @return Lazy task containing true when the element is found, otherwise
     * false on timeout
     *
     * @example
     * @code
     * const bool found = co_await session.wait_for_element("main", 5s);
     * const bool heading = co_await session.wait_for_element(
     *     "//h1", 5s, bidi::ElementSelectorType::xpath);
     * @endcode
     */
    [[nodiscard]] auto wait_for_element(
        std::string_view selector,
        std::chrono::milliseconds timeout = std::chrono::seconds{5},
        ElementSelectorType type = ElementSelectorType::css,
        const std::source_location &loc = std::source_location::current())
        -> Task<bool>;

    /**
     * @brief Type-safe JavaScript evaluation (ASYNC)
     *
     * Evaluates expression and automatically converts result to specified type.
     * Eliminates manual JSON parsing boilerplate.
     *
     * @tparam T Expected return type, or void to discard the result
     * @param expression JavaScript code to evaluate
     * @return Task<T> - Typed result (lazy, awaitable)
     *
     * @throws std::runtime_error if conversion fails
     * @throws ScriptEvaluateException if script execution fails
     *
     * @example
     * @code
     * // Instead of manual parsing:
     * auto result = co_await session.evaluate("document.readyState");
     * std::string state = result.at("value").as_string();  // Manual!
     *
     * // Type-safe alternative:
     * auto state = co_await
     * session.evaluate_as<std::string>("document.readyState");
     *
     * // Works with all JSON-compatible types:
     * auto count = co_await
     * session.evaluate_as<int>("document.links.length");
     * auto visible = co_await session.evaluate_as<bool>("document.hasFocus()");
     * @endcode
     */
    template <typename T>
    [[nodiscard]] auto evaluate_as(
        std::string_view expression,
        const std::source_location &loc = std::source_location::current())
        -> Task<T> {
        return evaluate_as_outcome<T>(expression, loc);
    }

    /**
     * @brief Type-safe evaluation with fallback (ASYNC)
     *
     * @tparam T Expected return type
     * @param expression JavaScript code to evaluate
     * @param fallback Default value if evaluation or conversion fails
     * @return Task<T> - Typed result or fallback
     *
     * @example
     * @code
     * auto title = co_await session.evaluate_as_or("document.title",
     *                                               std::string("Untitled"));
     * auto count = co_await session.evaluate_as_or("document.links.length",
     * 0);
     * @endcode
     */
    template <typename T>
    [[nodiscard]] auto evaluate_as_or(
        std::string_view expression, T fallback,
        const std::source_location &loc = std::source_location::current())
        -> Task<T> {
        return evaluate(expression, loc)
            .map([fallback = std::move(fallback),
                  loc](boost::json::object result) -> T {
                (void)loc; // suppress unused parameter warning
                return bidi::script::extract_value_or(result, fallback);
            });
    }

    /**
     * @brief Policy-aware JavaScript evaluation (ASYNC)
     *
     * Uses script evaluation policy to control exception handling.
     * With return_outcome policy, script exceptions are captured in the result
     * instead of being thrown, allowing inspection of exception details.
     *
     * @param expression JavaScript code to evaluate
     * @param policy Exception handling policy
     * @return Task<script::ScriptEvalOutcome> - Result with optional exception
     *
     * @example
     * @code
     * using namespace bidi::script;
     * auto outcome = co_await session.evaluate_outcome(
     *     "nonexistent.property",
     *     script_eval_policy::return_outcome
     * );
     *
     * if (outcome.has_exception()) {
     *     std::cerr << "Script error: " << outcome.exception->text << "\n";
     *     std::cerr << "Line: " << outcome.exception->line_number.value_or(-1)
     * << "\n"; } else {
     *     // Process result
     * }
     * @endcode
     */
    [[nodiscard]] auto evaluate_outcome(
        std::string_view expression,
        const std::source_location &loc = std::source_location::current())
        -> Task<script::ScriptEvalOutcome> {
        return evaluate_outcome(expression, config_.default_script_policy, loc);
    }

    [[nodiscard]] auto evaluate_outcome(
        std::string_view expression, script::script_eval_policy policy,
        const std::source_location &loc = std::source_location::current())
        -> Task<script::ScriptEvalOutcome> {
        if (!client_guard_) {
            throw std::runtime_error(
                "Evaluate called before run() - WebSocket not connected");
        }
        return client_guard_->client()->evaluate(expression, context_id_,
                                                 policy, true, loc);
    }

    /**
     * @brief Type-safe policy-aware evaluation (ASYNC)
     *
     * Combines policy-aware evaluation with type-safe extraction.
     * Provides rich exception details when script fails.
     *
     * @tparam T Expected return type
     * @param expression JavaScript code to evaluate
     * @param policy Exception handling policy
     * @return Task<T> - Typed result
     *
     * @throws ScriptEvaluateException with full details if script fails
     * @throws std::runtime_error if type conversion fails
     *
     * @example
     * @code
     * try {
     *     auto title = co_await session.evaluate_as_outcome<std::string>(
     *         "document.title"
     *     );
     * } catch (const script::ScriptEvaluateException &e) {
     *     std::cerr << "Script error at line "
     *               << e.details().line_number.value_or(-1) << ": "
     *               << e.details().text << "\n";
     * }
     * @endcode
     */
    template <typename T>
    [[nodiscard]] auto evaluate_as_outcome(
        std::string_view expression,
        const std::source_location &loc = std::source_location::current())
        -> Task<T> {
        return evaluate_as_outcome<T>(expression, config_.default_script_policy,
                                      loc);
    }

    template <typename T>
    [[nodiscard]] auto evaluate_as_outcome(
        std::string_view expression, script::script_eval_policy policy,
        const std::source_location &loc = std::source_location::current())
        -> Task<T> {
        return evaluate_outcome(expression, policy, loc)
            .map(
                [expr = std::string(expression)](
                    const script::ScriptEvalOutcome &outcome) -> T {
                    try {
                        return script::extract_value_from_outcome<T>(outcome);
                    } catch (const script::ScriptEvaluateException &) {
                        throw;
                    } catch (const std::exception &e) {
                        throw std::runtime_error(
                            std::format("evaluate_as_outcome failed for "
                                        "expression '{}': {}",
                                        expr, e.what()));
                    }
                },
                loc);
    }

    /**
     * @brief Create type-safe JavaScript function caller
     *
     * Wraps FunctionBidi with automatic context management.
     * The returned callable can be invoked multiple times with C++ arguments
     * that are automatically marshalled to JavaScript.
     *
     * @tparam Result Expected C++ return type
     * @tparam Args C++ argument types (automatically marshalled)
     * @param function_declaration JavaScript function source code
     * @param policy Script exception handling policy
     * @param loc Source location for debugging
     * @return FunctionBidi callable object
     *
     * @example Basic arithmetic
     * @code
     * auto add = session.make_function<int, int, int>(
     *     "function(a, b) { return a + b; }"
     * );
     * auto result = co_await add(2, 3);  // returns 5
     * @endcode
     *
     * @example DOM queries
     * @code
     * auto get_element_count = session.make_function<int, std::string>(
     *     "function(selector) { "
     *     "  return document.querySelectorAll(selector).length; "
     *     "}"
     * );
     * auto div_count = co_await get_element_count("div");
     * auto link_count = co_await get_element_count("a");
     * @endcode
     *
     * @example String manipulation
     * @code
     * auto get_attribute = session.make_function<std::string, std::string,
     * std::string>( "function(selector, attr) { " "  return
     * document.querySelector(selector).getAttribute(attr); "
     *     "}"
     * );
     * auto href = co_await get_attribute("a.first", "href");
     * @endcode
     *
     * @see FunctionBidi for implementation details
     * @see bidi::script::make_function_caller for underlying factory
     */
    template <typename Result, typename... Args>
    [[nodiscard]] auto make_function(
        std::string function_declaration,
        const std::source_location &loc = std::source_location::current())
        -> script::FunctionBidi<Result, Args...> {
        return make_function<Result, Args...>(std::move(function_declaration),
                                              config_.default_script_policy,
                                              loc);
    }

    template <typename Result, typename... Args>
    [[nodiscard]] auto make_function(
        std::string function_declaration, script::script_eval_policy policy,
        const std::source_location &loc = std::source_location::current())
        -> script::FunctionBidi<Result, Args...> {
        if (!client_guard_) {
            throw std::runtime_error(
                "make_function requires an active BiDi session");
        }
        (void)loc; // Available for debugging via GDB
        return script::make_function_caller<Result, Args...>(
            client_guard_->client(), context_id_,
            std::move(function_declaration), policy);
    }

    /**
     * Run one workflow and wait for pending commands up to the configured
     * pending operations timeout. Commands still pending when the wait
     * expires stay active on the session.
     * Successful workflows reuse the BiDi connection and browsing context.
     * If initialization or a workflow throws, the BiDi connection is closed
     * before rethrowing. A later run reconnects to the owned HTTP session.
     * Call run from outside the executor. Concurrent runs are rejected.
     * When borrowing an io_context, the caller runs it throughout the session.
     */
    template <typename WorkflowFunc> auto run(WorkflowFunc &&workflow) -> int {
        if (!running_) {
            throw std::logic_error("AutomationSession is closed");
        }
        if (running_->test_and_set(std::memory_order_acquire)) {
            throw std::logic_error(
                "AutomationSession already has an active workflow");
        }

        struct ReleaseRun {
            std::atomic_flag &running;
            ~ReleaseRun() { running.clear(std::memory_order_release); }
        } release{*running_};

        if (!runner_) {
            throw std::logic_error("AutomationSession is closed");
        }
        if (runner_->get_executor().running_in_this_thread()) {
            throw std::logic_error("AutomationSession::run requires a caller "
                                   "outside its executor");
        }

        if (runner_->get().stopped()) {
            throw std::logic_error("AutomationSession executor is stopped");
        }

        auto execute =
            [this, workflow = std::forward<WorkflowFunc>(
                       workflow)]() mutable -> boost::asio::awaitable<int> {
            int result = 0;
            std::exception_ptr workflow_error;
            try {
                co_await initialize_client();
                result = co_await workflow();
                co_await client_guard_->client()
                    ->session()
                    ->await_pending_operations_complete(
                        config_.pending_operations_timeout);
            } catch (...) {
                workflow_error = std::current_exception();
            }

            if (workflow_error) {
                try {
                    co_await shutdown_client();
                } catch (...) {
                    logging::log_error(
                        "AutomationSession cleanup after workflow failure", {},
                        std::current_exception());
                }
                std::rethrow_exception(workflow_error);
            }
            co_return result;
        };

        return boost::asio::co_spawn(runner_->get(), std::move(execute),
                                     boost::asio::use_future)
            .get();
    }

    /**
     * @brief Access the underlying Client (escape hatch for advanced usage)
     *
     * ⚠️ **WARNING**: Use only if AutomationSession doesn't expose needed API.
     * Mixing direct Client access with AutomationSession can cause:
     *
     * **Potential Issues:**
     * - Dual resource management (both session and user managing same
     * resources)
     * - Context confusion (operating on wrong browsing context)
     * - Undefined behavior (concurrent operations without synchronization)
     * - RAII violations (manual cleanup interfering with automatic cleanup)
     *
     * **When to use this escape hatch:**
     * - Operations not exposed by AutomationSession API
     * - Access to advanced Client features
     * - Custom session introspection
     * - BiDi commands not yet wrapped by high-level API
     *
     * **When NOT to use:**
     * - Operations that AutomationSession already provides
     * - Operations that modify browsing context (use session methods)
     * - Manual cleanup (rely on AutomationSession destructor)
     * - Basic navigation/evaluation (use session convenience methods)
     *
     * **Safety Guidelines:**
     * - Never call client->close() (let AutomationSession manage lifecycle)
     * - Prefer session.context_id() over creating new contexts
     * - Don't bypass session's cleanup guarantees
     * - Be aware of context_id_ managed by AutomationSession
     *
     * @return Reference to shared_ptr<Client>
     *
     * @example Advanced operation not exposed by AutomationSession
     * @code
     * auto client = session.client();
     * auto info = co_await client->get_session_info();
     * @endcode
     *
     * @see evaluate() for basic script evaluation
     * @see make_function() for function invocation
     * @note Prefer AutomationSession APIs when available
     */
    [[nodiscard]] auto client() -> std::shared_ptr<Client> & {
        return client_guard_->client();
    }

    /**
     * @brief Access the underlying Client (const, escape hatch for advanced
     * usage)
     *
     * @return Const reference to shared_ptr<Client>
     */
    [[nodiscard]] auto client() const -> const std::shared_ptr<Client> & {
        return client_guard_->client();
    }

    /**
     * @brief Explicitly cleanup BiDi resources (subscriptions, connections)
     *
     * Can be called before destruction for early cleanup. Safe to call
     * multiple times (idempotent) from outside the session's executor while
     * no workflow is active.
     *
     * Destruction from the session's executor defers cleanup. A borrowed
     * context must remain alive until this cleanup finishes.
     */
    void cleanup() noexcept;

    /**
     * @brief Check if cleanup has been completed
     *
     * @return true if cleanup() has been called
     */
    [[nodiscard]] auto is_cleaned_up() const noexcept -> bool {
        return !runner_;
    }

    /**
     * @brief Get the default browsing context ID
     *
     * @return String view of the context ID
     */
    [[nodiscard]] auto context_id() const -> std::string_view {
        return context_id_;
    }

    /**
     * @brief Get current session configuration (read-only access)
     *
     * Provides access to the configuration used to initialize this session.
     * Useful for inspecting defaults or sharing config across sessions.
     *
     * @return Const reference to AutomationSessionConfig
     *
     * @example
     * @code
     * auto& cfg = session.config();
     * std::cout << "Timeout: " << cfg.pending_operations_timeout.count() <<
     * "ms\n";
     * @endcode
     */
    [[nodiscard]] auto config() const -> const AutomationSessionConfig & {
        return config_;
    }

    /**
     * @brief Access the io_context (escape hatch for custom async operations)
     *
     * ⚠️ **WARNING**: Use only if direct Boost.Asio APIs are necessary.
     * Incorrect sequencing can cause severe issues:
     *
     * **Potential Hazards:**
     * - Race conditions (multiple workflows running in parallel)
     *   Example: Two co_spawns modifying shared state concurrently
     * - Deadlocks (blocking inside coroutine)
     *   Example: Calling .get() on Task inside awaitable
     * - Crashes (destruction during active operations)
     *   Example: AutomationSession destroyed while custom operation pending
     * - Undefined behavior (modifying AutomationSession internal state)
     *   Example: Manually restarting io_context while run() is active
     *
     * **When to use this escape hatch:**
     * - Custom timers or I/O operations not provided by AutomationSession
     * - Advanced async patterns (race, all, timeout with custom logic)
     * - Integration with other Boost.Asio-based libraries
     * - Performance optimization requiring direct executor access
     *
     * **When NOT to use:**
     * - Operations that AutomationSession already provides
     * - Parallel co_spawn without synchronization mechanisms
     * - Manual stopping/restarting of io_context (managed by runner_)
     * - Operations that interfere with session lifecycle
     *
     * **Safety Guidelines:**
     * - Never call io_context.stop() manually (managed by runner_)
     * - Keep an external io_context running through cleanup
     * - Always use boost::asio::detached for fire-and-forget spawns
     * - Be aware that custom operations extend session lifetime
     * - Ensure custom operations complete before session destruction
     *
     * **Threading Model:**
     * - io_context runs on single background thread (no mutex needed)
     * - All operations posted to io_context are serialized
     * - Custom operations share the same event loop as BiDi operations
     * - No data races possible within single io_context
     *
     * @return Reference to boost::asio::io_context
     *
     * @example Custom async operation with timer
     * @code
     * auto& io = session.get_io_context();
     * boost::asio::co_spawn(
     *     io,
     *     [&]() -> boost::asio::awaitable<void> {
     *         boost::asio::steady_timer timer(io, std::chrono::seconds{1});
     *         co_await timer.async_wait(boost::asio::use_awaitable);
     *         // Custom async work
     *         co_return;
     *     },
     *     boost::asio::detached
     * );
     * @endcode
     *
     * @see run() for safe workflow orchestration
     * @see navigate() for safe navigation operations
     * @note This is a true escape hatch. Use with EXTREME caution!
     */
    [[nodiscard]] auto get_io_context() -> boost::asio::io_context & {
        return runner_->get();
    }

    // Movable but not copyable
    AutomationSession(AutomationSession &&) = default;
    auto operator=(AutomationSession &&) -> AutomationSession &;
    AutomationSession(const AutomationSession &) = delete;
    auto operator=(const AutomationSession &) -> AutomationSession & = delete;

    ~AutomationSession() noexcept;

    static constexpr auto DEFAULT_CLEANUP_TIMEOUT =
        AutomationSessionConfig::default_pending_operations_timeout;

    void set_pending_operations_timeout(std::chrono::milliseconds timeout) {
        if (timeout < std::chrono::milliseconds::zero()) {
            throw std::invalid_argument(
                "Pending operations timeout must be non-negative");
        }
        config_.pending_operations_timeout = timeout;
    }

    [[nodiscard]] auto get_pending_operations_timeout() const
        -> std::chrono::milliseconds {
        return config_.pending_operations_timeout;
    }

  private:
    // Private constructor - use start() factory
    // Phase 1: HTTP-only initialization (before WebSocket connect)
    AutomationSession(std::unique_ptr<IoContextRunner> runner,
                      std::string websocket_url,
                      std::shared_ptr<SessionGuard> session_guard,
                      AutomationSessionConfig config);

    auto initialize_client() -> boost::asio::awaitable<void>;
    auto set_cache_behavior(bool bypass, std::chrono::milliseconds timeout)
        -> boost::asio::awaitable<void>;
    auto shutdown_client() -> boost::asio::awaitable<void>;
    void shutdown_client_blocking() noexcept;
    void release_client() noexcept;
    void release_resources() noexcept;
    static auto run_element_wait(std::shared_ptr<Client> client,
                                 std::string context,
                                 boost::json::array arguments,
                                 std::chrono::milliseconds timeout,
                                 Task<bool> result, std::source_location loc)
        -> boost::asio::awaitable<void>;
    static auto release_element_wait(std::shared_ptr<core::BiDiSession> session,
                                     std::string realm, std::string handle,
                                     bool cancel, std::source_location loc)
        -> boost::asio::awaitable<void>;

    std::unique_ptr<std::atomic_flag> running_{
        std::make_unique<std::atomic_flag>()};
    std::unique_ptr<IoContextRunner> runner_;
    std::unique_ptr<ClientGuard> client_guard_;
    std::string context_id_;

    // WebSocket endpoint for the lifetime of the owned HTTP session.
    std::string websocket_url_;
    std::shared_ptr<SessionGuard> session_guard_;

    // Session configuration (stored for reference and Phase 1 application)
    AutomationSessionConfig config_;
    std::vector<std::string> preload_script_ids_;
    Client::Subscription configured_events_;

    // Network intercept handler (RAII cleanup, created in run() if enabled)
    std::shared_ptr<NetworkInterceptHandler> network_handler_;
};

} // namespace bidi
