/*
 *	PROGRAM:		Http Client UDR.
 *	MODULE:			libmain.cpp
 *	DESCRIPTION:	Implementation of Http Client procedures and functions.
 * 
 *  The contents of this file are subject to the Initial
 *  Developer's Public License Version 1.0 (the "License");
 *  you may not use this file except in compliance with the
 *  License. You may obtain a copy of the License at
 *  http://www.firebirdsql.org/en/initial-developer-s-public-license-version-1-0/.
 *
 *  Software distributed under the License is distributed AS IS,
 *  WITHOUT WARRANTY OF ANY KIND, either express or implied.
 *  See the License for the specific language governing rights
 *  and limitations under the License.
 *
 *  The Original Code was created by Simonov Denis
 *  for the open source project "IBSurgeon Http Client UDR".
 *
 *  Copyright (c) 2023-2025 Simonov Denis <sim-mail@list.ru>
 *  and all contributors signed below.
 *
 *  All Rights Reserved.
 *  Contributor(s): ______________________________________.
 */

#include "UDR.h"
#include <string>
#include <string_view>
#include <memory>
#include <vector>
#include <unordered_map>
#include <algorithm>
#include <sstream>
#include <cstdarg>
#include <curl/curl.h>

// for old curl versions
#ifndef CURL_VERSION_BITS
#define CURL_VERSION_BITS(x,y,z) ((x)<<16|(y)<<8|(z))
#endif

#ifndef CURL_AT_LEAST_VERSION
#define CURL_AT_LEAST_VERSION(x,y,z) \
  (LIBCURL_VERSION_NUM >= CURL_VERSION_BITS(x, y, z))
#endif

namespace {

    constexpr unsigned int BUFFER_LARGE = 16384;
    constexpr size_t MAX_SEGMENT_SIZE = 65535;

    // trim from start (in place)
    static inline void ltrim(std::string& s) {
        s.erase(s.begin(), std::find_if(s.begin(), s.end(), [](unsigned char ch) {
            return !std::isspace(ch);
            }));
    }

    // trim from end (in place)
    static inline void rtrim(std::string& s) {
        s.erase(std::find_if(s.rbegin(), s.rend(), [](unsigned char ch) {
            return !std::isspace(ch);
            }).base(), s.end());
    }

    // trim from both ends (in place)
    static inline void trim(std::string& s) {
        rtrim(s);
        ltrim(s);
    }

    template <typename T>
    class AutoCurlFreeClear
    {
    public:
        static void clear(T* ptr)
        {
            if (ptr)
                curl_free(ptr);
        }
    };

    template <typename T>
    class AutoCurlCleanupClear
    {
    public:
        static void clear(T* ptr)
        {
            if (ptr)
                curl_easy_cleanup(ptr);
        }
    };

    template <typename T>
    class AutoCurlUrlCleanupClear
    {
    public:
        static void clear(T* ptr)
        {
            if (ptr)
                curl_url_cleanup(ptr);
        }
    };

    template <typename T>
    class AutoCurlHeadersFreeClear
    {
    public:
        static void clear(T* ptr)
        {
            if (ptr)
                curl_slist_free_all(ptr);
        }
    };

    template <typename T> class AutoCurlFree : public Firebird::AutoImpl<T, AutoCurlFreeClear<T> >
    {
    public:
        AutoCurlFree(T* ptr = nullptr)
            : Firebird::AutoImpl<T, AutoCurlFreeClear<T> >(ptr)
        {
        }
    };

    template <typename T> class AutoCurlCleanup : public Firebird::AutoImpl<T, AutoCurlCleanupClear<T> >
    {
    public:
        AutoCurlCleanup(T* ptr = nullptr)
            : Firebird::AutoImpl<T, AutoCurlCleanupClear<T> >(ptr)
        {
        }
    };

    template <typename T> class AutoCurlUrlCleanup : public Firebird::AutoImpl<T, AutoCurlUrlCleanupClear<T> >
    {
    public:
        AutoCurlUrlCleanup(T* ptr = nullptr)
            : Firebird::AutoImpl<T, AutoCurlUrlCleanupClear<T> >(ptr)
        {
        }
    };

    template <typename T> class AutoCurlHeadersFree : public Firebird::AutoImpl<T, AutoCurlHeadersFreeClear<T> >
    {
    public:
        AutoCurlHeadersFree(T* ptr = nullptr)
            : Firebird::AutoImpl<T, AutoCurlHeadersFreeClear<T> >(ptr)
        {
        }
    };

    [[noreturn]]
    void throwException(Firebird::ThrowStatusWrapper* const status, const char* message, ...)
    {
        std::vector<char> buffer(BUFFER_LARGE);

        va_list ptr;
        va_start(ptr, message);
        vsnprintf(buffer.data(), BUFFER_LARGE, message, ptr);
        va_end(ptr);

        ISC_STATUS statusVector[] = {
            isc_arg_gds, isc_random,
            isc_arg_string, (ISC_STATUS)buffer.data(),
            isc_arg_end
        };
        throw Firebird::FbException(status, statusVector);
    }

    enum class HttpMethod {
        Get,
        Head,
        Post,
        Put,
        Patch,
        Delete,
        Options,
        Trace,
        None
    };

    HttpMethod getHttpMethod(std::string_view httpMethod) noexcept
    {
        if (httpMethod == "GET") {
            return HttpMethod::Get;
        }
        if (httpMethod == "HEAD") {
            return HttpMethod::Head;
        }
        if (httpMethod == "POST") {
            return HttpMethod::Post;
        }
        if (httpMethod == "PUT") {
            return HttpMethod::Put;
        }
        if (httpMethod == "PATCH") {
            return HttpMethod::Patch;
        }
        if (httpMethod == "DELETE") {
            return HttpMethod::Delete;
        }
        if (httpMethod == "OPTIONS") {
            return HttpMethod::Options;
        }
        if (httpMethod == "TRACE") {
            return HttpMethod::Trace;
        }
        return HttpMethod::None;
    }


    std::string httpVersionToString(long http_version)
    {
        switch (http_version) {
        case CURL_HTTP_VERSION_1_0:
            return "HTTP/1.0";
        case CURL_HTTP_VERSION_1_1:
            return "HTTP/1.1";
#if CURL_AT_LEAST_VERSION(7,33,0)
        case CURL_HTTP_VERSION_2_0:
            return "HTTP/2";
#endif      
#if CURL_AT_LEAST_VERSION(7,66,0)
        case CURL_HTTP_VERSION_3:
            return "HTTP/3";
#endif        
        default:
            return "";
        }
    }

    using CURLoptionValues = std::unordered_map<CURLoption, std::string>;

    CURLoption getCURLOptionFromString(std::string_view option)
    {
        if (option == "CURLOPT_DNS_SERVERS") {
            return CURLOPT_DNS_SERVERS;
        }
        else if (option == "CURLOPT_PORT") {
            return CURLOPT_PORT;
        }
        else if (option == "CURLOPT_PROXY") {
            return CURLOPT_PROXY;
        }
#if CURL_AT_LEAST_VERSION(7,52,0)
        else if (option == "CURLOPT_PRE_PROXY") {
            return CURLOPT_PRE_PROXY;
        }
#endif
        else if (option == "CURLOPT_PROXYPORT") {
            return CURLOPT_PROXYPORT;
        }
        else if (option == "CURLOPT_PROXYUSERPWD") {
            return CURLOPT_PROXYUSERPWD;
        }
        else if (option == "CURLOPT_PROXYUSERNAME") {
            return CURLOPT_PROXYUSERNAME;
        }
        else if (option == "CURLOPT_PROXYPASSWORD") {
            return CURLOPT_PROXYPASSWORD;
        }
#if CURL_AT_LEAST_VERSION(7,52,0)
        else if (option == "CURLOPT_PROXY_TLSAUTH_USERNAME") {
            return CURLOPT_PROXY_TLSAUTH_USERNAME;
        }
        else if (option == "CURLOPT_PROXY_TLSAUTH_PASSWORD") {
            return CURLOPT_PROXY_TLSAUTH_PASSWORD;
        }
        else if (option == "CURLOPT_PROXY_TLSAUTH_TYPE") {
            return CURLOPT_PROXY_TLSAUTH_TYPE;
        }
#endif
#if CURL_AT_LEAST_VERSION(7,21,4)
        else if (option == "CURLOPT_TLSAUTH_USERNAME") {
            return CURLOPT_TLSAUTH_USERNAME;
        }
        else if (option == "CURLOPT_TLSAUTH_PASSWORD") {
            return CURLOPT_TLSAUTH_PASSWORD;
        }
        else if (option == "CURLOPT_TLSAUTH_TYPE") {
            return CURLOPT_TLSAUTH_TYPE;
        }
#endif
        else if (option == "CURLOPT_SSL_VERIFYHOST") {
            return CURLOPT_SSL_VERIFYHOST;
        }
        else if (option == "CURLOPT_SSL_VERIFYPEER") {
            return CURLOPT_SSL_VERIFYPEER;
        }
        else if (option == "CURLOPT_SSLCERT") {
            return CURLOPT_SSLCERT;
        }
        else if (option == "CURLOPT_SSLKEY") {
            return CURLOPT_SSLKEY;
        }
        else if (option == "CURLOPT_SSLCERTTYPE") {
            return CURLOPT_SSLCERTTYPE;
        }
        else if (option == "CURLOPT_CAINFO") {
            return CURLOPT_CAINFO;
        }
        else if (option == "CURLOPT_TIMEOUT") {
            return CURLOPT_TIMEOUT;
        }
        else if (option == "CURLOPT_TIMEOUT_MS") {
            return CURLOPT_TIMEOUT_MS;
        }
        else if (option == "CURLOPT_TCP_KEEPALIVE") {
            return CURLOPT_TCP_KEEPALIVE;
        }
        else if (option == "CURLOPT_TCP_KEEPIDLE") {
            return CURLOPT_TCP_KEEPIDLE;
        }
#if CURL_AT_LEAST_VERSION(7,25,0)
        else if (option == "CURLOPT_TCP_KEEPINTVL") {
            return CURLOPT_TCP_KEEPINTVL;
        }
#endif
        else if (option == "CURLOPT_CONNECTTIMEOUT") {
            return CURLOPT_CONNECTTIMEOUT;
        }
        else if (option == "CURLOPT_USERAGENT") {
            return CURLOPT_USERAGENT;
        }
        else if (option == "CURLOPT_FOLLOWLOCATION") {
            return CURLOPT_FOLLOWLOCATION;
        }
        else if (option == "CURLOPT_MAXREDIRS") {
            return CURLOPT_MAXREDIRS;
        }
        else {
            std::string sOption(option);
            throw std::runtime_error(std::string("Unsupported CURL option ") + sOption);
        }
    }

    std::string extractResponseStatusText(long http_version, long statusCode, const std::string& headers)
    {
        // parse status text from header
        std::string preStatusText = httpVersionToString(http_version) + " " + std::to_string(statusCode) + " ";

        auto start = headers.find(preStatusText);
        if (start == std::string::npos) return "";
        auto offset = start + preStatusText.size();

        auto end = headers.find("\r\n", offset);
        if (end == std::string::npos) {
            end = headers.find("\n", offset);
        }
        if (end == std::string::npos) return "";

        return headers.substr(offset, end - offset);
    }


    size_t read_callback(char* ptr, size_t size, size_t nmemb, void* userdata)
    {
        std::istream* from = reinterpret_cast<std::istream*>(userdata);
        if (!from)
            return CURL_READFUNC_ABORT;

        if (from->eof()) return 0;

        const size_t capacity = size * nmemb;
        from->read(reinterpret_cast<char*>(ptr), capacity);

        return from->gcount();
    }

    size_t write_data(void* ptr, size_t size, size_t nmemb, void* stream)
    {
        std::string data((const char*)ptr, (size_t)size * nmemb);
        *((std::ostringstream*)stream) << data;
        return size * nmemb;
    }

    CURLoptionValues parseCurlOptions(const std::string& options)
    {
        CURLoptionValues optionValues;
        size_t offset = 0;
        while (offset < options.size()) {
            size_t lPos = options.find("\r\n", offset);
            if (lPos == std::string::npos) {
                lPos = options.find("\n", offset);
            }
            std::string line = options.substr(offset, lPos - offset);
            trim(line);
            if (!line.empty()) {
                size_t eqPos = line.find("=");
                if (eqPos == std::string::npos)
                    throw std::runtime_error("Invalid options string");
                std::string key = line.substr(0, eqPos);
                trim(key);
                std::transform(key.begin(), key.end(), key.begin(), ::toupper);
                std::string value = line.substr(eqPos + 1);
                trim(value);

                auto option = getCURLOptionFromString(key);
                optionValues[option] = value;
            }
            if (lPos == std::string::npos)
                offset = options.size();
            else
                offset = lPos + 1;
        }
        return optionValues;
    }

    void setCurlOptions(CURL* curl, const CURLoptionValues& options)
    {
        for (const auto& [option, value] : options) {
            switch (option) {
            case CURLOPT_PORT:
                curl_easy_setopt(curl, CURLOPT_PORT, std::stol(value));
                break;

            case CURLOPT_DNS_SERVERS:
                curl_easy_setopt(curl, CURLOPT_DNS_SERVERS, value.c_str());
                break;

            case CURLOPT_PROXY:
                curl_easy_setopt(curl, CURLOPT_PROXY, value.c_str());
                break;

#if CURL_AT_LEAST_VERSION(7,52,0)
            case CURLOPT_PRE_PROXY:
                curl_easy_setopt(curl, CURLOPT_PRE_PROXY, value.c_str());
                break;
#endif

            case CURLOPT_PROXYPORT:
                curl_easy_setopt(curl, CURLOPT_PROXYPORT, std::stol(value));
                break;

            case CURLOPT_PROXYUSERPWD:
                curl_easy_setopt(curl, CURLOPT_PROXYUSERPWD, value.c_str());
                break;

            case CURLOPT_PROXYUSERNAME:
                curl_easy_setopt(curl, CURLOPT_PROXYUSERNAME, value.c_str());
                break;

            case CURLOPT_PROXYPASSWORD:
                curl_easy_setopt(curl, CURLOPT_PROXYPASSWORD, value.c_str());
                break;

#if CURL_AT_LEAST_VERSION(7,52,0)
            case CURLOPT_PROXY_TLSAUTH_USERNAME:
                curl_easy_setopt(curl, CURLOPT_PROXY_TLSAUTH_USERNAME, value.c_str());
                break;

            case CURLOPT_PROXY_TLSAUTH_PASSWORD:
                curl_easy_setopt(curl, CURLOPT_PROXY_TLSAUTH_PASSWORD, value.c_str());
                break;

            case CURLOPT_PROXY_TLSAUTH_TYPE:
                curl_easy_setopt(curl, CURLOPT_PROXY_TLSAUTH_TYPE, value.c_str());
                break;
#endif

#if CURL_AT_LEAST_VERSION(7,21,4)
            case CURLOPT_TLSAUTH_USERNAME:
                curl_easy_setopt(curl, CURLOPT_TLSAUTH_USERNAME, value.c_str());
                break;

            case CURLOPT_TLSAUTH_PASSWORD:
                curl_easy_setopt(curl, CURLOPT_TLSAUTH_PASSWORD, value.c_str());
                break;

            case CURLOPT_TLSAUTH_TYPE:
                curl_easy_setopt(curl, CURLOPT_TLSAUTH_TYPE, value.c_str());
                break;
#endif

            case CURLOPT_SSL_VERIFYHOST:
                curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, std::stol(value));
                break;

            case CURLOPT_SSL_VERIFYPEER:
                curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, std::stol(value));
                break;

            case CURLOPT_SSLCERT:
                curl_easy_setopt(curl, CURLOPT_SSLCERT, value.c_str());
                break;

            case CURLOPT_SSLKEY:
                curl_easy_setopt(curl, CURLOPT_SSLKEY, value.c_str());
                break;

            case CURLOPT_SSLCERTTYPE:
                curl_easy_setopt(curl, CURLOPT_SSLCERTTYPE, value.c_str());
                break;

            case CURLOPT_CAINFO:
                curl_easy_setopt(curl, CURLOPT_CAINFO, value.c_str());
                break;

            case CURLOPT_TIMEOUT:
                curl_easy_setopt(curl, CURLOPT_TIMEOUT, std::stol(value));
                break;

            case CURLOPT_TIMEOUT_MS:
                curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, std::stol(value));
                break;

            case CURLOPT_TCP_KEEPALIVE:
                curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, std::stol(value));
                break;

            case CURLOPT_TCP_KEEPIDLE:
                curl_easy_setopt(curl, CURLOPT_TCP_KEEPIDLE, std::stol(value));
                break;

#if CURL_AT_LEAST_VERSION(7,25,0)
            case CURLOPT_TCP_KEEPINTVL:
                curl_easy_setopt(curl, CURLOPT_TCP_KEEPINTVL, std::stol(value));
                break;
#endif

            case CURLOPT_CONNECTTIMEOUT:
                curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, std::stol(value));
                break;

            case CURLOPT_USERAGENT:
                curl_easy_setopt(curl, CURLOPT_USERAGENT, value.c_str());
                break;

            case CURLOPT_FOLLOWLOCATION:
                curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, std::stol(value));
                break;

            case CURLOPT_MAXREDIRS:
                curl_easy_setopt(curl, CURLOPT_MAXREDIRS, std::stol(value));
                break;
            }
        }
        // Some default values differ from those accepted in libCurl.
        if (options.find(CURLOPT_FOLLOWLOCATION) == options.cend()) {
            // go to the "Location:" specified in the HTTP header
            curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        }
        if (options.find(CURLOPT_MAXREDIRS) == options.cend()) {
            curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 50L);
        }
    }
}


/*
  PROCEDURE HTTP_REQUEST (
    METHOD               VARCHAR(7) NOT NULL,
    URL                  VARCHAR(8191) NOT NULL,
    REQUEST_BODY         BLOB SUB_TYPE BINARY,
    REQUEST_TYPE         VARCHAR(256),
    HEADERS              VARCHAR(8191),
    OPTIONS              VARCHAR(8191)
  )
  RETURNS (
    STATUS_CODE          SMALLINT,
    STATUS_TEXT          VARCHAR(256),
    RESPONSE_TYPE        VARCHAR(256),
    RESPONSE_BODY        BLOB SUB_TYPE BINARY,
    RESPONSE_HEADERS     BLOB SUB_TYPE TEXT
  )
  EXTERNAL NAME 'http_client_udr!sendHttpRequest'
  ENGINE UDR;
*/

FB_UDR_BEGIN_PROCEDURE(sendHttpRequest)

    FB_UDR_MESSAGE(InMessage,
        (FB_INTL_VARCHAR(28, 0), method)
        (FB_INTL_VARCHAR(32765, 0), url)
        (FB_BLOB, body)
        (FB_INTL_VARCHAR(1024, 0), contentType)
        (FB_INTL_VARCHAR(32765, 0), headers)
        (FB_INTL_VARCHAR(32765, 0), options)
    );

    FB_UDR_MESSAGE(OutMessage,
        (FB_SMALLINT, statusCode)
        (FB_INTL_VARCHAR(1024, 0), statusText)
        (FB_INTL_VARCHAR(1024, 0), contentType)
        (FB_BLOB, body)
        (FB_BLOB, headers)
    );

    FB_UDR_EXECUTE_PROCEDURE
    {
        m_att.reset(context->getAttachment(status));
        m_tra.reset(context->getTransaction(status));

        if (in->methodNull) {
            throwException(status, "HTTP_METHOD can not be NULL.");
        }
        std::string_view svHttpMethod(in->method.str, in->method.length);

        auto httpMethod = getHttpMethod(svHttpMethod);

        if (in->urlNull) {
            throwException(status, "URL can not be NULL.");
        }
        const std::string url(in->url.str, in->url.length);

        AutoCurlCleanup<CURL> curl(curl_easy_init());

        if (!curl) {
            throwException(status, "Can't initialize CURL.");
        }

        // buffer for storing text errors
        char curlErrorBuffer[CURL_ERROR_SIZE] = { '\0' };
        curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, curlErrorBuffer);

        // set url
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());

        // set Http method
        switch (httpMethod) {
        case HttpMethod::Get: 
            break;
        case HttpMethod::Head:
            curl_easy_setopt(curl, CURLOPT_NOBODY, 1L); // HEAD
            break;
        case HttpMethod::Post:
            curl_easy_setopt(curl, CURLOPT_POST, 1L); // POST
            break;
        case HttpMethod::Put:
            curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
            break;
        case HttpMethod::Patch:
            curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PATCH");
            break;
        case HttpMethod::Delete:
            curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "DELETE");
            break;
        case HttpMethod::Options:
            curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "OPTIONS");
            break;
        case HttpMethod::Trace:
            curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "TRACE");
            break;
        default:
        {
            std::string sHttpMethod(svHttpMethod);
            throwException(status, "Unsupported HTTP method %s.", sHttpMethod.c_str());
            break;
        }
        }
        
        if (!in->optionsNull) {
            std::string curlOptions(in->options.str, in->options.length);
            try {
                setCurlOptions(curl, parseCurlOptions(curlOptions));
            }
            catch (const std::runtime_error &e) {
                throwException(status, e.what());
            }
            catch (const std::invalid_argument& e) {
                throwException(status, e.what());
            }
            catch (const std::out_of_range& e) {
                throwException(status, e.what());
            }
        }

        // collecting headers
        struct curl_slist* headers = nullptr;
        // content-type
        if (!in->contentTypeNull) {
            std::string contentType(in->contentType.str, in->contentType.length);
            contentType = std::string("Content-Type: ") + contentType;
            headers = curl_slist_append(headers, contentType.c_str());
        }
        // other headers
        if (!in->headersNull) {
            std::string sHeaders(in->headers.str, in->headers.length);
            std::size_t prev = 0, pos;
            while ((pos = sHeaders.find_first_of("\r\n", prev)) != std::string::npos)
            {
                if (pos > prev) {
                    std::string header = sHeaders.substr(prev, pos - prev);
                    if (!header.empty()) {
                        headers = curl_slist_append(headers, header.c_str());
                    }
                }
                prev = pos + 1;
            }
        }
        // auto-delete headers
        AutoCurlHeadersFree<curl_slist> autoHeaders(headers);
        // set headers
        if (headers) {
            curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        }

        std::stringstream requestBody{};
        if (!in->bodyNull) {
            Firebird::AutoRelease<Firebird::IBlob> bodyBlob(m_att->openBlob(status, m_tra, &in->body, 0, nullptr));
            bool eof = false;
            std::vector<char> vBuffer(MAX_SEGMENT_SIZE);
            auto buffer = vBuffer.data();
            while (!eof) {
                unsigned int l = 0;
                switch (bodyBlob->getSegment(status, MAX_SEGMENT_SIZE, buffer, &l))
                {
                case Firebird::IStatus::RESULT_OK:
                case Firebird::IStatus::RESULT_SEGMENT:
                    requestBody.write(buffer, l);
                    break;
                default:
                    bodyBlob->close(status);
                    bodyBlob.release();
                    eof = true;
                    break;
                }
            }
            // set beginning of stream
            requestBody.seekg(0, std::ios::beg);
            
            curl_easy_setopt(curl, CURLOPT_READDATA, &requestBody);
            curl_easy_setopt(curl, CURLOPT_READFUNCTION, read_callback);
        }

        // function called by cURL to record received headers 
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &m_responseHeaders);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, write_data);
        // function called by cURL to record the received data 
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &m_response);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_data);


        // execute a request
        CURLcode curlResult = curl_easy_perform(curl);

        if (curlResult == CURLE_OK) {
            out->statusCodeNull = FB_FALSE;
            if (curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &out->statusCode) != CURLE_OK) {
                throwException(status, curlErrorBuffer);
            }

            char* contentType = nullptr;
            if (curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &contentType) == CURLE_OK) {
                if (contentType) {
                    out->contentTypeNull = FB_FALSE;
                    m_resonseContentType.assign(contentType);
                }
                else {
                    out->contentTypeNull = FB_TRUE;
                }
            }
            else {
                throwException(status, curlErrorBuffer);
            }

#if CURL_AT_LEAST_VERSION(7,50,0)
            curl_easy_getinfo(curl, CURLINFO_HTTP_VERSION, &m_http_version);
#else
            m_http_version = CURL_HTTP_VERSION_1_1;
#endif
            m_needFetch = true;
        }
        else {
            std::string curlErrorMessage(curlErrorBuffer);
            if (curlErrorMessage.empty())
                curlErrorMessage.assign(curl_easy_strerror(curlResult));

            throwException(status, curlErrorMessage.c_str());
        }


    }

    Firebird::AutoRelease<Firebird::IAttachment> m_att{ nullptr };
    Firebird::AutoRelease<Firebird::ITransaction> m_tra{ nullptr };

    bool m_needFetch = false;
    std::ostringstream m_response{};
    std::ostringstream m_responseHeaders{};
    std::string m_resonseContentType{ "" };
    long m_http_version = 0;

    FB_UDR_FETCH_PROCEDURE
    {
        if (!m_needFetch) {
            return false;
        }
        m_needFetch = !m_needFetch;
        // response headers
        const std::string headers = m_responseHeaders.str();
        out->headersNull = headers.empty() ? FB_TRUE : FB_FALSE;
        if (!out->headersNull) {
            auto statusText = extractResponseStatusText(m_http_version, out->statusCode, headers);
            out->statusTextNull = statusText.empty();
            if (!out->statusTextNull) {
                if (statusText.size() > 1024) {
                    throwException(status, "The STATUS_TEXT value is too long.");
                }
                out->statusText.length = static_cast<USHORT>(std::min<size_t>(statusText.size(), 1024));
                statusText.copy(out->statusText.str, out->statusText.length);
            }

            const unsigned char bpb[] = {
                isc_bpb_version1,
                isc_bpb_type, 1, isc_bpb_type_stream,
                isc_bpb_storage, 1, isc_bpb_storage_temp
            };

            Firebird::AutoRelease<Firebird::IBlob> headersBlob(
                m_att->createBlob(status, m_tra, &out->headers, sizeof(bpb), bpb)
            );

            size_t str_len = headers.length();
            size_t offset = 0;
            std::vector<char> vBuffer(MAX_SEGMENT_SIZE);
            {
                char* buffer = vBuffer.data();
                while (str_len > 0) {
                    const auto len = std::min<size_t>(str_len, MAX_SEGMENT_SIZE);
                    memcpy(buffer, headers.data() + offset, len);
                    headersBlob->putSegment(status, static_cast<unsigned int>(len), buffer);
                    offset += len;
                    str_len -= len;
                }
            }
            headersBlob->close(status);
            headersBlob.release();
        }

        // response body
        const std::string response = m_response.str();
        out->bodyNull = response.empty() ? FB_TRUE : FB_FALSE;
        if (!out->bodyNull) {
            const unsigned char bpb[] = {
                isc_bpb_version1,
                isc_bpb_type, 1, isc_bpb_type_stream,
                isc_bpb_storage, 1, isc_bpb_storage_temp
            };

            Firebird::AutoRelease<Firebird::IBlob> responseBodyBlob =
                m_att->createBlob(status, m_tra, &out->body, sizeof(bpb), bpb);

            size_t str_len = response.length();
            size_t offset = 0;
            std::vector<char> vBuffer(MAX_SEGMENT_SIZE);
            {
                char* buffer = vBuffer.data();
                while (str_len > 0) {
                    const auto len = std::min<size_t>(str_len, MAX_SEGMENT_SIZE);
                    memcpy(buffer, response.data() + offset, len);
                    responseBodyBlob->putSegment(status, static_cast<unsigned int>(len), buffer);
                    offset += len;
                    str_len -= len;
                }
            }
            responseBodyBlob->close(status);
            responseBodyBlob.release();
        }
        // contentType
        if (!out->contentTypeNull) {
            if (m_resonseContentType.size() > 1024) {
                throwException(status, "The CONTENT_TYPE value is too long.");
            }

            out->contentType.length = static_cast<USHORT>(std::min<size_t>(m_resonseContentType.size(), 1024));
            m_resonseContentType.copy(out->contentType.str, out->contentType.length);
        }

        return true;
    }

FB_UDR_END_PROCEDURE


/*
  FUNCTION URL_ENCODE (
    STR VARCHAR(8191),
  )
  RETURNS VARCHAR(8191)
  EXTERNAL NAME 'http_client_udr!urlEncode'
  ENGINE UDR;
*/

FB_UDR_BEGIN_FUNCTION(urlEncode)

    FB_UDR_MESSAGE(InMessage,
        (FB_INTL_VARCHAR(32765, 0), str)
    );

    FB_UDR_MESSAGE(OutMessage,
        (FB_INTL_VARCHAR(32765, 0), str)
    );

    FB_UDR_EXECUTE_FUNCTION
    {
        if (in->strNull) {
            out->strNull = FB_TRUE;
            return;
        }
        out->strNull = FB_FALSE;
        

        AutoCurlCleanup<CURL> curl(curl_easy_init());

        if (!curl) {
            throwException(status, "Can't initialize CURL.");
        }

        AutoCurlFree<char> output = curl_easy_escape(curl, in->str.str, in->str.length);
        if (output.hasData()) {
            const std::string_view str(output);
            if (str.size() > 32765) {
                throwException(status, "The URL encode value is too long.");
            }
            out->str.length = static_cast<USHORT>(std::min<size_t>(str.size(), 32765));
            str.copy(out->str.str, out->str.length);
        }

    }

FB_UDR_END_FUNCTION

/*
  FUNCTION URL_DECODE (
    STR VARCHAR(8191),
  )
  RETURNS VARCHAR(8191)
  EXTERNAL NAME 'http_client_udr!urlDecode'
  ENGINE UDR;
*/

FB_UDR_BEGIN_FUNCTION(urlDecode)

    FB_UDR_MESSAGE(InMessage,
        (FB_INTL_VARCHAR(32765, 0), str)
    );

    FB_UDR_MESSAGE(OutMessage,
        (FB_INTL_VARCHAR(32765, 0), str)
    );

    FB_UDR_EXECUTE_FUNCTION
    {
        if (in->strNull) {
            out->strNull = FB_TRUE;
            return;
        }
        out->strNull = FB_FALSE;


        AutoCurlCleanup<CURL> curl(curl_easy_init());

        if (!curl) {
            throwException(status, "Can't initialize CURL.");
        }

        int outLength = 0;
        AutoCurlFree<char> output = curl_easy_unescape(curl, in->str.str, in->str.length, &outLength);
        if (output.hasData()) {
            std::string_view str(output, outLength);
            if (str.size() > 32765) {
                throwException(status, "The URL decode value is too long.");
            }
            out->str.length = static_cast<USHORT>(std::min<size_t>(str.size(), 32765));
            str.copy(out->str.str, out->str.length);
        }

    }

FB_UDR_END_FUNCTION

/*
  PROCEDURE PARSE_URL (
    URL                  VARCHAR(8191)
  )
  RETURNS (
    URL_SCHEME           VARCHAR(64),
    URL_USER             VARCHAR(64),
    URL_PASSWORD         VARCHAR(64),
    URL_HOST             VARCHAR(256),
    URL_PORT             INTEGER,
    URL_PATH             VARCHAR(8191),
    URL_QUERY            VARCHAR(8191),
    URL_FRAGMENT         VARCHAR(8191)
  )
  EXTERNAL NAME 'http_client_udr!parseUrl'
  ENGINE UDR;
*/

FB_UDR_BEGIN_PROCEDURE(parseUrl)

    FB_UDR_MESSAGE(InMessage,
        (FB_INTL_VARCHAR(32765, 0), url)
    );

    FB_UDR_MESSAGE(OutMessage,
        (FB_INTL_VARCHAR(256, 0), scheme)
        (FB_INTL_VARCHAR(256, 0), user)
        (FB_INTL_VARCHAR(256, 0), password)
        (FB_INTL_VARCHAR(1024, 0), host)
        (FB_INTEGER, port)
        (FB_INTL_VARCHAR(32765, 0), path)
        (FB_INTL_VARCHAR(32765, 0), query)
        (FB_INTL_VARCHAR(32765, 0), fragment)
    );

    FB_UDR_EXECUTE_PROCEDURE
    {
#if CURL_AT_LEAST_VERSION(7,62,0)
        m_needFetch = !in->urlNull;
        if (!in->urlNull) {
            const std::string sUrl(in->url.str, in->url.length);

            AutoCurlUrlCleanup<CURLU> hUrl(curl_url());
            auto rc = curl_url_set(hUrl, CURLUPART_URL, sUrl.c_str(), 0);
            if (rc != CURLUE_OK) {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
            // scheme
            char* scheme = nullptr;
            rc = curl_url_get(hUrl, CURLUPART_SCHEME, &scheme, 0);
            if (!rc) {
                out->schemeNull = FB_FALSE;
                if (scheme) {
                    const std::string sScheme(scheme);
                    curl_free(scheme);

                    if (sScheme.size() > 256) {
                        throwException(status, "The SCHEME part of the URL is too long.");
                    }
                    out->scheme.length = static_cast<USHORT>(std::min<size_t>(sScheme.size(), 256));
                    sScheme.copy(out->scheme.str, out->scheme.length);
                }
                else {
                    out->schemeNull = FB_TRUE;
                }
            }
            else if (rc == CURLUE_NO_SCHEME) {
                out->schemeNull = FB_TRUE;
            }
            else {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
            // user
            char* user = nullptr;
            rc = curl_url_get(hUrl, CURLUPART_USER, &user, 0);
            if (!rc) {
                out->userNull = FB_FALSE;
                if (user) {
                    const std::string sUser(user);
                    curl_free(user);

                    if (sUser.size() > 256) {
                        throwException(status, "The USER part of the URL is too long.");
                    }
                    out->user.length = static_cast<USHORT>(std::min<size_t>(sUser.size(), 256));
                    sUser.copy(out->user.str, out->user.length);
                }
                else {
                    out->userNull = FB_TRUE;
                }
            }
            else if (rc == CURLUE_NO_USER) {
                out->userNull = FB_TRUE;
            }
            else {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
            // password
            char* password = nullptr;
            rc = curl_url_get(hUrl, CURLUPART_PASSWORD, &password, 0);
            if (!rc) {
                out->passwordNull = FB_FALSE;
                if (password) {
                    const std::string sPassword(password);
                    curl_free(password);

                    if (sPassword.size() > 256) {
                        throwException(status, "The PASSWORD part of the URL is too long.");
                    }
                    out->password.length = static_cast<USHORT>(std::min<size_t>(sPassword.size(), 256));
                    sPassword.copy(out->password.str, out->password.length);
                }
                else {
                    out->passwordNull = FB_TRUE;
                }
            }
            else if (rc == CURLUE_NO_PASSWORD) {
                out->passwordNull = FB_TRUE;
            }
            else {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
            // host
            char* host = nullptr;
            rc = curl_url_get(hUrl, CURLUPART_HOST, &host, 0);
            if (!rc) {
                out->hostNull = FB_FALSE;
                if (host) {
                    const std::string sHost(host);
                    curl_free(host);

                    if (sHost.size() > 1024) {
                        throwException(status, "The HOST part of the URL is too long.");
                    }
                    out->host.length = static_cast<USHORT>(std::min<size_t>(sHost.size(), 1024));
                    sHost.copy(out->host.str, out->host.length);
                }
                else {
                    out->hostNull = FB_TRUE;
                }
            }
            else if (rc == CURLUE_NO_HOST) {
                out->hostNull = FB_TRUE;
            }
            else {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
            // port
            char* port = nullptr;
            rc = curl_url_get(hUrl, CURLUPART_PORT, &port, 0);
            if (!rc) {
                out->portNull = FB_FALSE;
                if (port) {
                    const std::string sPort(port);
                    curl_free(port);

                    if (sPort.size() > 5) {
                        throwException(status, "The PORT part of the URL is too long.");
                    }
                    try {
                        out->port = std::stol(sPort);
                    }
                    catch (const std::invalid_argument& e) {
                        throwException(status, e.what());
                    }
                    catch (const std::out_of_range& e) {
                        throwException(status, e.what());
                    }
                }
                else {
                    out->portNull = FB_TRUE;
                }
            }
            else if (rc == CURLUE_NO_PORT) {
                out->portNull = FB_TRUE;
            }
            else {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
            // path
            char* path = nullptr;
            rc = curl_url_get(hUrl, CURLUPART_PATH, &path, 0);
            if (!rc) {
                out->pathNull = FB_FALSE;
                if (path) {
                    const std::string sPath(path);
                    curl_free(path);

                    if (sPath.size() > 32765) {
                        throwException(status, "The PATH part of the URL is too long.");
                    }
                    out->path.length = static_cast<USHORT>(std::min<size_t>(sPath.size(), 32765));
                    sPath.copy(out->path.str, out->path.length);
                }
                else {
                    out->pathNull = FB_TRUE;
                }
            }
            else {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
            // query
            char* query = nullptr;
            rc = curl_url_get(hUrl, CURLUPART_QUERY, &query, 0);
            if (!rc) {
                out->queryNull = FB_FALSE;
                if (query) {
                    const std::string sQuery(query);
                    curl_free(query);

                    if (sQuery.size() > 32765) {
                        throwException(status, "The QUERY part of the URL is too long.");
                    }
                    out->query.length = static_cast<USHORT>(std::min<size_t>(sQuery.size(), 32765));
                    sQuery.copy(out->query.str, out->query.length);
                }
                else {
                    out->queryNull = FB_TRUE;
                }
            }
            else if (rc == CURLUE_NO_QUERY) {
                out->queryNull = FB_TRUE;
            }
            else {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
            // fragment
            char* fragment = nullptr;
            rc = curl_url_get(hUrl, CURLUPART_FRAGMENT, &fragment, 0);
            if (!rc) {
                out->fragmentNull = FB_FALSE;
                if (fragment) {
                    const std::string sFragment(fragment);
                    curl_free(fragment);

                    if (sFragment.size() > 32765) {
                        throwException(status, "The FRAGMENT part of the URL is too long.");
                    }
                    out->fragment.length = static_cast<USHORT>(std::min<size_t>(sFragment.size(), 32765));
                    sFragment.copy(out->fragment.str, out->fragment.length);
                }
                else {
                    out->fragmentNull = FB_TRUE;
                }
            }
            else if (rc == CURLUE_NO_FRAGMENT) {
                out->fragmentNull = FB_TRUE;
            }
            else {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
        }
#else
        throwException(status, "The function is not supported with the current version of libcurl (minimum version 7.62.0). Recompile the library with the updated version of libcurl.");
#endif
    }

    bool m_needFetch = false;

    FB_UDR_FETCH_PROCEDURE
    {
        bool needFetch = m_needFetch;
        m_needFetch = false;
        return needFetch;
    }

FB_UDR_END_PROCEDURE

/*
  FUNCTION BUILD_URL (
    URL_SCHEME           VARCHAR(64) NOT NULL,
    URL_USER             VARCHAR(64),
    URL_PASSWORD         VARCHAR(64),
    URL_HOST             VARCHAR(256) NOT NULL,
    URL_PORT             INTEGER,
    URL_PATH             VARCHAR(8191),
    URL_QUERY            VARCHAR(8191),
    URL_FRAGMENT         VARCHAR(8191)
  )
  RETURNS VARCHAR(8191)
  EXTERNAL NAME 'http_client_udr!buildUrl'
  ENGINE UDR;
*/

FB_UDR_BEGIN_FUNCTION(buildUrl)

    FB_UDR_MESSAGE(InMessage,
        (FB_INTL_VARCHAR(256, 0), scheme)
        (FB_INTL_VARCHAR(256, 0), user)
        (FB_INTL_VARCHAR(256, 0), password)
        (FB_INTL_VARCHAR(1024, 0), host)
        (FB_INTEGER, port)
        (FB_INTL_VARCHAR(32765, 0), path)
        (FB_INTL_VARCHAR(32765, 0), query)
        (FB_INTL_VARCHAR(32765, 0), fragment)
    );

    FB_UDR_MESSAGE(OutMessage,
        (FB_INTL_VARCHAR(32765, 0), url)
    );

    FB_UDR_EXECUTE_FUNCTION
    {
#if CURL_AT_LEAST_VERSION(7,62,0)
        AutoCurlUrlCleanup<CURLU> hUrl(curl_url());
        CURLUcode rc = CURLUE_OK;
        // scheme
        if (!in->schemeNull) {
            std::string scheme(in->scheme.str, in->scheme.length);
            rc = curl_url_set(hUrl, CURLUPART_SCHEME, scheme.c_str(), 0);
            if (rc) {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
        }
        // user
        if (!in->userNull) {
            std::string user(in->user.str, in->user.length);
            rc = curl_url_set(hUrl, CURLUPART_USER, user.c_str(), 0);
            if (rc) {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
        }
        // password
        if (!in->passwordNull) {
            std::string password(in->password.str, in->password.length);
            rc = curl_url_set(hUrl, CURLUPART_PASSWORD, password.c_str(), 0);
            if (rc) {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
        }
        // host
        if (!in->hostNull) {
            std::string host(in->host.str, in->host.length);
            rc = curl_url_set(hUrl, CURLUPART_HOST, host.c_str(), 0);
            if (rc) {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
        }
        // port
        if (!in->portNull) {
            std::string port = std::to_string(in->port);
            rc = curl_url_set(hUrl, CURLUPART_PORT, port.c_str(), 0);
            if (rc) {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
        }
        // path
        if (!in->pathNull) {
            std::string path(in->path.str, in->path.length);
            rc = curl_url_set(hUrl, CURLUPART_PATH, path.c_str(), 0);
            if (rc) {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
        }
        // query
        if (!in->queryNull) {
            std::string query(in->query.str, in->query.length);
            rc = curl_url_set(hUrl, CURLUPART_QUERY, query.c_str(), 0);
            if (rc) {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
        }
        // fragment
        if (!in->fragmentNull) {
            std::string fragment(in->fragment.str, in->fragment.length);
            rc = curl_url_set(hUrl, CURLUPART_FRAGMENT, fragment.c_str(), 0);
            if (rc) {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
        }
        // build URL
        out->urlNull = FB_TRUE;
        char* url = nullptr;
        rc = curl_url_get(hUrl, CURLUPART_URL, &url, 0);
        if (rc == CURLUE_OK) {
            std::string sUrl(url);
            curl_free(url);

            out->urlNull = FB_FALSE;

            if (sUrl.size() > 32765) {
                throwException(status, "The URL is too long.");
            }
            out->url.length = static_cast<USHORT>(std::min<size_t>(sUrl.size(), 32765));
            sUrl.copy(out->url.str, out->url.length);
        } 
        else {
            std::string errorMessage(curl_url_strerror(rc));
            throwException(status, errorMessage.c_str());
        }
#else
        throwException(status, "The function is not supported with the current version of libcurl (minimum version 7.62.0). Recompile the library with the updated version of libcurl.");
#endif
    }

FB_UDR_END_FUNCTION

/*
  FUNCTION URL_APPEND_QUERY (
    URL                  VARCHAR(8191) NOT NULL,
    URL_QUERY            VARCHAR(8191),
    URL_ENCODE           BOOLEAN NOT NULL DEFAULT FALSE
  )
  RETURNS VARCHAR(8191)
  EXTERNAL NAME 'http_client_udr!urlAppendQuery'
  ENGINE UDR;
*/

FB_UDR_BEGIN_FUNCTION(urlAppendQuery)

    FB_UDR_MESSAGE(InMessage,
        (FB_INTL_VARCHAR(32765, 0), url)
        (FB_INTL_VARCHAR(32765, 0), query)
        (FB_BOOLEAN, urlEncode)
    );

    FB_UDR_MESSAGE(OutMessage,
        (FB_INTL_VARCHAR(32765, 0), url)
    );

    FB_UDR_EXECUTE_FUNCTION
    {
#if CURL_AT_LEAST_VERSION(7,62,0)
        AutoCurlUrlCleanup<CURLU> hUrl(curl_url());
        CURLUcode rc = CURLUE_OK;
        // url
        std::string url(in->url.str, in->url.length);
        rc = curl_url_set(hUrl, CURLUPART_URL, url.c_str(), 0);
        if (rc) {
            std::string errorMessage(curl_url_strerror(rc));
            throwException(status, errorMessage.c_str());
        }
        // query
        if (!in->queryNull) {
            std::string query(in->query.str, in->query.length);
            rc = curl_url_set(hUrl, CURLUPART_QUERY, query.c_str(), in->urlEncode ? CURLU_APPENDQUERY | CURLU_URLENCODE : CURLU_APPENDQUERY);
            if (rc) {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
        }

        // build URL
        out->urlNull = FB_TRUE;
        char* url_out = nullptr;
        rc = curl_url_get(hUrl, CURLUPART_URL, &url_out, 0);
        if (rc == CURLUE_OK) {
            std::string sUrl(url_out);
            curl_free(url_out);

            out->urlNull = FB_FALSE;

            if (sUrl.size() > 32765) {
                throwException(status, "The URL is too long.");
            }
            out->url.length = static_cast<USHORT>(std::min<size_t>(sUrl.size(), 32765));
            sUrl.copy(out->url.str, out->url.length);
        }
        else {
            std::string errorMessage(curl_url_strerror(rc));
            throwException(status, errorMessage.c_str());
        }
#else
        throwException(status, "The function is not supported with the current version of libcurl (minimum version 7.62.0). Recompile the library with the updated version of libcurl.");
#endif
    }

FB_UDR_END_FUNCTION

/*
  FUNCTION APPEND_QUERY (
    URL_QUERY            VARCHAR(8191),
    NEW_QUERY            VARCHAR(8191),
    URL_ENCODE           BOOLEAN NOT NULL DEFAULT FALSE
  )
  RETURNS VARCHAR(8191)
  EXTERNAL NAME 'http_client_udr!appendQuery'
  ENGINE UDR;
*/

FB_UDR_BEGIN_FUNCTION(appendQuery)

    FB_UDR_MESSAGE(InMessage,
        (FB_INTL_VARCHAR(32765, 0), query)
        (FB_INTL_VARCHAR(32765, 0), newQuery)
        (FB_BOOLEAN, urlEncode)
    );

    FB_UDR_MESSAGE(OutMessage,
        (FB_INTL_VARCHAR(32765, 0), query)
    );

    FB_UDR_EXECUTE_FUNCTION
    {
#if CURL_AT_LEAST_VERSION(7,62,0)
        AutoCurlUrlCleanup<CURLU> hUrl(curl_url());
        CURLUcode rc = CURLUE_OK;
        rc = curl_url_set(hUrl, CURLUPART_URL, "http://localhost", 0);
        if (rc) {
            std::string errorMessage(curl_url_strerror(rc));
            throwException(status, errorMessage.c_str());
        }
        // query
        if (!in->queryNull) {
            std::string query(in->query.str, in->query.length);
            rc = curl_url_set(hUrl, CURLUPART_QUERY, query.c_str(), 0);
            if (rc) {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
        }
        // new query
        if (!in->newQueryNull) {
            std::string newQuery(in->newQuery.str, in->newQuery.length);
            rc = curl_url_set(hUrl, CURLUPART_QUERY, newQuery.c_str(), in->urlEncode ? CURLU_APPENDQUERY | CURLU_URLENCODE : CURLU_APPENDQUERY);
            if (rc) {
                std::string errorMessage(curl_url_strerror(rc));
                throwException(status, errorMessage.c_str());
            }
        }


        // query
        char* query_out = nullptr;
        rc = curl_url_get(hUrl, CURLUPART_QUERY, &query_out, 0);
        if (!rc) {
            out->queryNull = FB_FALSE;
            if (query_out) {
                const std::string sQuery(query_out);
                curl_free(query_out);

                if (sQuery.size() > 32765) {
                    throwException(status, "The QUERY part of the URL is too long.");
                }
                out->query.length = static_cast<USHORT>(std::min<size_t>(sQuery.size(), 32765));
                sQuery.copy(out->query.str, out->query.length);
            }
            else {
                out->queryNull = FB_TRUE;
            }
        }
        else if (rc == CURLUE_NO_QUERY) {
            out->queryNull = FB_TRUE;
        }
        else {
            std::string errorMessage(curl_url_strerror(rc));
            throwException(status, errorMessage.c_str());
        }
#else
        throwException(status, "The function is not supported with the current version of libcurl (minimum version 7.62.0). Recompile the library with the updated version of libcurl.");
#endif
    }

FB_UDR_END_FUNCTION


/*
  PROCEDURE PARSE_HEADERS (
    HEADERS              BLOB SUB_TYPE TEXT
  )
  RETURNS (
    HEADER_LINE          VARCHAR(8191),
    HEADER_NAME          VARCHAR(256),
    HEADER_VALUE         VARCHAR(8191)
  )
  EXTERNAL NAME 'http_client_udr!parseHeaders'
  ENGINE UDR;
*/

FB_UDR_BEGIN_PROCEDURE(parseHeaders)

    FB_UDR_MESSAGE(InMessage,
        (FB_BLOB, headers)
    );

    FB_UDR_MESSAGE(OutMessage,
        (FB_INTL_VARCHAR(32765, 0), headerLine)
        (FB_INTL_VARCHAR(1024, 0), headerName)
        (FB_INTL_VARCHAR(32765, 0), headerValue)
    );

    FB_UDR_EXECUTE_PROCEDURE
    {
        Firebird::AutoRelease<Firebird::IAttachment> att(context->getAttachment(status));
        Firebird::AutoRelease<Firebird::ITransaction> tra(context->getTransaction(status));

        
        if (!in->headersNull) {
            Firebird::AutoRelease<Firebird::IBlob> headersBlob(att->openBlob(status, tra, &in->headers, 0, nullptr));
            bool eof = false;
            std::vector<char> vBuffer(MAX_SEGMENT_SIZE);
            auto buffer = vBuffer.data();
            while (!eof) {
                unsigned int l = 0;
                switch (headersBlob->getSegment(status, static_cast<unsigned int>(MAX_SEGMENT_SIZE), buffer, &l))
                {
                case Firebird::IStatus::RESULT_OK:
                case Firebird::IStatus::RESULT_SEGMENT:
                    headers.write(buffer, l);
                    break;
                default:
                    headersBlob->close(status);
                    headersBlob.release();
                    eof = true;
                    break;
                }
            }
            // set beginning of stream
            headers.seekg(0, std::ios::beg);
        }
    }

    std::stringstream headers{};

    FB_UDR_FETCH_PROCEDURE
    {
        std::string line;
        if (std::getline(headers, line, '\n')) {
            trim(line);
            // Skip empty lines.
            while (line.empty()) {
                if (!std::getline(headers, line, '\n')) {
                    return false;
                }
                trim(line);
            }

            if (line.size() > 1024) {
                throwException(status, "The Header line is too long.");
            }

            out->headerLineNull = FB_FALSE;
            out->headerLine.length = static_cast<USHORT>(std::min<size_t>(line.size(), 32765));
            line.copy(out->headerLine.str, out->headerLine.length);

            auto colonPos = line.find(":");
            if (colonPos != std::string::npos) {
                out->headerNameNull = FB_FALSE;
                out->headerValueNull = FB_FALSE;

                std::string name = line.substr(0, colonPos);
                std::string value = line.substr(colonPos + 1);

                trim(name);             
                if (name.size() > 1024) {
                    throwException(status, "The Header name is too long.");
                }
                out->headerName.length = static_cast<USHORT>(std::min<size_t>(name.size(), 1024));
                name.copy(out->headerName.str, out->headerName.length);

                trim(value);
                if (value.size() > 32765) {
                    throwException(status, "The Header value is too long.");
                }
                out->headerValue.length = static_cast<USHORT>(std::min<size_t>(value.size(), 32765));
                value.copy(out->headerValue.str, out->headerValue.length);
            } 
            else {
                out->headerNameNull = FB_TRUE;
                out->headerValueNull = FB_TRUE;
            }

            return true;
        }
        return false;
    }

FB_UDR_END_PROCEDURE


/*
  FUNCTION GET_HEADER_VALUE (
    HEADERS              BLOB SUB_TYPE TEXT,
    HEADER_NAME          VARCHAR(256)
  )
  RETURNS VARCHAR(8191)
  EXTERNAL NAME 'http_client_udr!getHeaderValue'
  ENGINE UDR;
*/

FB_UDR_BEGIN_FUNCTION(getHeaderValue)

    FB_UDR_MESSAGE(InMessage,
        (FB_BLOB, headers)
        (FB_INTL_VARCHAR(1024, 0), headerName)
    );

    FB_UDR_MESSAGE(OutMessage,
        (FB_INTL_VARCHAR(32765, 0), headerValue)
    );

    FB_UDR_EXECUTE_FUNCTION
    {
        if (in->headersNull || in->headerNameNull) {
            out->headerValueNull = FB_TRUE;
            return;
        }
        
        std::string headerName(in->headerName.str, in->headerName.length);
        std::transform(headerName.begin(), headerName.end(), headerName.begin(), ::toupper);

        Firebird::AutoRelease<Firebird::IAttachment> att(context->getAttachment(status));
        Firebird::AutoRelease<Firebird::ITransaction> tra(context->getTransaction(status));

        std::stringstream headers{};
        Firebird::AutoRelease<Firebird::IBlob> headersBlob(att->openBlob(status, tra, &in->headers, 0, nullptr));
        bool eof = false;
        std::vector<char> vBuffer(MAX_SEGMENT_SIZE);
        auto buffer = vBuffer.data();
        while (!eof) {
            unsigned int l = 0;
            switch (headersBlob->getSegment(status, static_cast<unsigned int>(MAX_SEGMENT_SIZE), buffer, &l))
            {
                case Firebird::IStatus::RESULT_OK:
                case Firebird::IStatus::RESULT_SEGMENT:
                    headers.write(buffer, l);
                    break;
                default:
                    headersBlob->close(status);
                    headersBlob.release();
                    eof = true;
                    break;
            }
        }
        // set beginning of stream
        headers.seekg(0, std::ios::beg);

        out->headerValueNull = FB_TRUE;

        std::string line;
        while (std::getline(headers, line, '\n')) {
            trim(line);

            auto colonPos = line.find(":");
            if (colonPos != std::string::npos) {
                std::string name = line.substr(0, colonPos);
                trim(name);
                std::transform(name.begin(), name.end(), name.begin(), ::toupper);

                if (name == headerName) {
                    std::string value = line.substr(colonPos + 1);
                    trim(value);
                    if (value.size() > 32765) {
                        throwException(status, "The Header value is too long.");
                    }
                    out->headerValueNull = FB_FALSE;
                    out->headerValue.length = static_cast<USHORT>(std::min<size_t>(value.size(), 32765));
                    value.copy(out->headerValue.str, out->headerValue.length);

                    break;
                }
            }
        }

    }

FB_UDR_END_FUNCTION

FB_UDR_IMPLEMENT_ENTRY_POINT
