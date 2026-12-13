export module webdriverclient.thread_pool;

import std;
export import webdriverclient.deps.boost;
import webdriverclient.http.curl;

export namespace webdriver {

inline auto global_thread_pool() -> boost::asio::thread_pool & {
    // Initialize curl before the pool so workers join before curl cleanup.
    static const auto &curl = CurlRAII::instance();
    static_cast<void>(curl);
    static std::size_t n =
        std::max<std::size_t>({static_cast<unsigned long>(1), 1U,
                               std::thread::hardware_concurrency()});
    static boost::asio::thread_pool pool(n);
    return pool;
}

} // namespace webdriver

export namespace webdriver {

struct ThreadPool {
    // if pool_shared is null, this object does not own the pool
    std::shared_ptr<boost::asio::thread_pool> pool_shared;

    ThreadPool()
        : pool_shared(std::make_shared<boost::asio::thread_pool>(
              std::max<std::size_t>(1, std::thread::hardware_concurrency()))) {}

    explicit ThreadPool(std::shared_ptr<boost::asio::thread_pool> external)
        : pool_shared(std::move(external)) {}

    auto get() -> boost::asio::thread_pool & { return *pool_shared; }
};

} // namespace webdriver
