// SPDX-License-Identifier: LGPL-2.1-only
/// @file http_client.mm
/// @brief NSURLSession implementation of buffered host HTTP.

#include "http_client.hpp"
#include <vitreo/case_fold.hpp>

#ifdef __APPLE__
#import <Foundation/Foundation.h>

namespace vitreo::platform::macos {

HttpResponse http_request(
    const std::string& method,
    const std::string& url,
    const std::unordered_map<std::string, std::string>& headers,
    const std::vector<uint8_t>& body)
{
    HttpResponse result;

    @autoreleasepool {
        NSString* nsUrl = [[NSString alloc] initWithUTF8String:url.c_str()];
        NSURL* nsURL = [NSURL URLWithString:nsUrl];
        if (!nsURL) return result;

        NSMutableURLRequest* request = [NSMutableURLRequest requestWithURL:nsURL];
        request.HTTPMethod = [[NSString alloc] initWithUTF8String:method.c_str()];
        request.timeoutInterval = 30.0;

        // Set headers
        for (const auto& [key, value] : headers) {
            NSString* nsKey = [[NSString alloc] initWithUTF8String:key.c_str()];
            NSString* nsVal = [[NSString alloc] initWithUTF8String:value.c_str()];
            [request setValue:nsVal forHTTPHeaderField:nsKey];
        }

        // Set body
        if (!body.empty()) {
            request.HTTPBody = [NSData dataWithBytes:body.data() length:body.size()];
        }

        // Synchronous request using semaphore
        __block NSData* responseData = nil;
        __block NSHTTPURLResponse* httpResponse = nil;
        __block NSError* requestError = nil;

        dispatch_semaphore_t sem = dispatch_semaphore_create(0);

        NSURLSessionDataTask* task = [[NSURLSession sharedSession]
            dataTaskWithRequest:request
            completionHandler:^(NSData* data, NSURLResponse* response, NSError* error) {
                // The session releases these when the handler returns, before
                // the waiting thread reads them; keep owned references.
                responseData = [data retain];
                httpResponse = (NSHTTPURLResponse*)[response retain];
                requestError = [error retain];
                dispatch_semaphore_signal(sem);
            }];
        [task resume];
        const bool timed_out =
            dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 30LL * NSEC_PER_SEC)) != 0;
        // Built without ARC: release the +1 from dispatch_semaphore_create.
        // The completion block holds its own reference, so this is safe even
        // when the wait timed out and the task is still in flight.
        dispatch_release(sem);
        if (timed_out) {
            [task cancel];
            return result;
        }
        struct ReleaseOnExit {
            NSData* data; NSHTTPURLResponse* response; NSError* error;
            ~ReleaseOnExit() { [data release]; [response release]; [error release]; }
        } release_on_exit{responseData, httpResponse, requestError};

        if (requestError || !httpResponse) {
            return result;
        }

        result.status_code = static_cast<int>(httpResponse.statusCode);
        result.success = true;

        // Copy response headers
        NSDictionary* respHeaders = httpResponse.allHeaderFields;
        for (NSString* key in respHeaders) {
            NSString* val = respHeaders[key];
            result.headers[ascii_to_lower([key UTF8String])] = std::string([val UTF8String]);
        }

        // Copy response body
        if (responseData && responseData.length > 0) {
            const uint8_t* bytes = static_cast<const uint8_t*>(responseData.bytes);
            result.body.assign(bytes, bytes + responseData.length);
        }
    }

    return result;
}

} // namespace vitreo::platform::macos

#else

namespace vitreo::platform::macos {

HttpResponse http_request(
    const std::string& /*method*/,
    const std::string& /*url*/,
    const std::unordered_map<std::string, std::string>& /*headers*/,
    const std::vector<uint8_t>& /*body*/)
{
    return HttpResponse{};
}

} // namespace vitreo::platform::macos

#endif
