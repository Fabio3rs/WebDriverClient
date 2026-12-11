/**
 *@file CurlRAII.hpp
 * @author Fabio Rossini Sluzala ()
 * @brief RAII encapsulated cURL library functions
 * @version 0.1
 *
 *
 */
#pragma once
#ifndef CURL_RAII_HPP
#define CURL_RAII_HPP
#include <chrono>
#include <curl/curl.h>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

/**
 * @brief RAII curl CURL* deallocator curl_easy_cleanup
 */
class curlraii {
  public:
    void operator()(CURL *curl) { curl_easy_cleanup(curl); }
};

/**
 * @brief RAII curl curl_slist deallocator curl_slist_free_all
 */
class curlslitraii {
  public:
    void operator()(curl_slist *curl) { curl_slist_free_all(curl); }
};

/**
 * @brief RAII curl typedefs with unique_ptr
 */
using curlraii_t = std::unique_ptr<CURL, curlraii>;
using curlslitraii_t = std::unique_ptr<curl_slist, curlslitraii>;

/**
 * @brief RAII curl callback class
 */
class curlCallBack {
  public:
    std::string buffer;
    long response_code{};
    CURLcode curl_perfm_res{};
    bool storedata{true};

    /**
     * @brief CURL callback definition, if userp->storedata is false it will
     * store nothing
     * @param[in] data Input data
     * @param[in] size Size of the elements
     * @param[in] nmemb Number of elements
     * @param[in] userp User pointer, in this case curlCallBack*
     *
     * @return Size written in bytes
     */
    static auto cb(void *data, size_t size, size_t nmemb, curlCallBack *userp)
        -> size_t {
        size_t realsize = size * nmemb;

        try {
            if (userp->storedata) {
                userp->buffer.insert(
                    userp->buffer.end(), reinterpret_cast<const char *>(data),
                    reinterpret_cast<const char *>(data) + realsize);
            }
        } catch (const std::exception &e) {
            std::cerr << "Error in curlCallBack::cb: " << e.what() << '\n';
        }

        return realsize;
    }

    curlCallBack() : curl_perfm_res(CURLE_OK) {}
};

class CurlRAII {
    CurlRAII();
    ~CurlRAII();

    CurlRAII(const CurlRAII &) = delete;
    CurlRAII(CurlRAII &&) = delete;

  public:
    /**
     * @brief similar to make_unique but with cURL curl_easy_init and curlraii_
     * @return curlraii_t object
     */
    static auto make_curl_easy() -> curlraii_t {
        static_cast<void>(instance());
        curlraii_t curl(curl_easy_init());
        if (!curl) {
            throw std::runtime_error("curl_easy_init failed");
        }
        curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
        return curl;
    }

    /**
     * @brief RAII version of curl_slist_append, create and append headers for
     * cURL
     * @param[out] ptr The curlslitraii_t variable to create/append
     */
    static void curl_slist_append_raii(curlslitraii_t &ptr, const char *str) {
        curl_slist *tmp = curl_slist_append(ptr.get(), str);

        if (tmp == nullptr) {
            throw std::runtime_error("Curl fail to run curl_slist_append");
        }

        if (!ptr) {
            ptr = curlslitraii_t(tmp);
        }

        /*
        cURL returns the first element from the curl_slist_append, that's what I
        am expecting in this function logic
        */
        if (ptr.get() != tmp) {
            throw std::logic_error(
                "curl curl_slist_append return ptr different");
        }
    }

    /**
     * @brief singleton of the CurlRAII class to call automatically
     * curl_global_init
     * @return CurlRAII& instance
     */
    static auto instance() -> CurlRAII &;

    static auto postJson(const std::string &url, const std::string &json,
                         std::chrono::milliseconds timeout = {})
        -> curlCallBack;

    static auto request(const std::string &httpVerb, const std::string &url,
                        const std::string &body = "",
                        std::chrono::milliseconds timeout = {}) -> curlCallBack;
};

#endif
