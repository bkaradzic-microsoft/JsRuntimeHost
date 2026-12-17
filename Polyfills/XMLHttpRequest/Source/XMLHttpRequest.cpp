#include "XMLHttpRequest.h"
#include <Babylon/JsRuntime.h>
#include <Babylon/Polyfills/XMLHttpRequest.h>
#include <arcana/tracing/trace_region.h>
#include <cstring>
#include <sstream>

namespace Babylon::Polyfills::Internal
{
    namespace
    {
        namespace ResponseType
        {
            constexpr const char* Text = "text";
            constexpr const char* ArrayBuffer = "arraybuffer";
            constexpr const char* Json = "json";

            XMLHttpResponseType StringToEnum(const std::string& value)
            {
                if (value == Text)
                    return XMLHttpResponseType::Text;
                if (value == ArrayBuffer)
                    return XMLHttpResponseType::ArrayBuffer;
                if (value == Json)
                    return XMLHttpResponseType::Json;

                throw std::runtime_error{"Unsupported response type: " + value};
            }

            const char* EnumToString(XMLHttpResponseType value)
            {
                switch (value)
                {
                    case XMLHttpResponseType::Text:
                        return Text;
                    case XMLHttpResponseType::ArrayBuffer:
                        return ArrayBuffer;
                    case XMLHttpResponseType::Json:
                        return Json;
                }

                throw std::runtime_error{"Invalid response type"};
            }
        }

        namespace MethodType
        {
            constexpr const char* Get = "GET";
            constexpr const char* Post = "POST";

            UrlLib::UrlMethod StringToEnum(const std::string& value)
            {
                if (value == Get)
                    return UrlLib::UrlMethod::Get;
                else if (value == Post)
                    return UrlLib::UrlMethod::Post;

                throw std::runtime_error{"Unsupported url method: " + value};
            }
        }

        namespace EventType
        {
            constexpr const char* ReadyStateChange = "readystatechange";
            constexpr const char* LoadEnd = "loadend";
            constexpr const char* Error = "error";
            constexpr const char* Load = "load";
            constexpr const char* Abort = "abort";
        }

        constexpr const char* JSON_PARSER_NAME = "__jsRuntimeHostParseXHRJson";
    }

    void XMLHttpRequest::Initialize(Napi::Env env)
    {
        static constexpr auto JS_XML_HTTP_REQUEST_CONSTRUCTOR_NAME = "XMLHttpRequest";

        Napi::Function func = DefineClass(
            env,
            JS_XML_HTTP_REQUEST_CONSTRUCTOR_NAME,
            {
                StaticValue("UNSENT", Napi::Value::From(env, 0)),
                StaticValue("OPENED", Napi::Value::From(env, 1)),
                StaticValue("HEADERS_RECEIVED", Napi::Value::From(env, 2)),
                StaticValue("LOADING", Napi::Value::From(env, 3)),
                StaticValue("DONE", Napi::Value::From(env, 4)),
                InstanceAccessor("readyState", &XMLHttpRequest::GetReadyState, nullptr),
                InstanceAccessor("response", &XMLHttpRequest::GetResponse, nullptr),
                InstanceAccessor("responseText", &XMLHttpRequest::GetResponseText, nullptr),
                InstanceAccessor("responseType", &XMLHttpRequest::GetResponseType, &XMLHttpRequest::SetResponseType),
                InstanceAccessor("responseURL", &XMLHttpRequest::GetResponseURL, nullptr),
                InstanceAccessor("status", &XMLHttpRequest::GetStatus, nullptr),
                InstanceAccessor("statusText", &XMLHttpRequest::GetStatusText, nullptr),
                // Non-standard, additive diagnostics: the normalized transport-error detail from
                // UrlLib, empty unless the request failed at the transport layer. Browsers do not
                // expose these, so spec-conformant code is unaffected; BN-aware code can read them
                // to tell a DNS failure from a refused connection or a missing local asset.
                InstanceAccessor("errorCode", &XMLHttpRequest::GetErrorCode, nullptr),
                InstanceAccessor("errorDetail", &XMLHttpRequest::GetErrorDetail, nullptr),
                InstanceMethod("getAllResponseHeaders", &XMLHttpRequest::GetAllResponseHeaders),
                InstanceMethod("getResponseHeader", &XMLHttpRequest::GetResponseHeader),
                InstanceMethod("setRequestHeader", &XMLHttpRequest::SetRequestHeader),
                InstanceMethod("addEventListener", &XMLHttpRequest::AddEventListener),
                InstanceMethod("removeEventListener", &XMLHttpRequest::RemoveEventListener),
                InstanceMethod("abort", &XMLHttpRequest::Abort),
                InstanceMethod("open", &XMLHttpRequest::Open),
                InstanceMethod("send", &XMLHttpRequest::Send),
            });
        func.Set(JSON_PARSER_NAME, Napi::Eval(env, "(function(parse) { return function(text) { try { return parse(text); } catch (error) { return null; } }; })(JSON.parse)", "XMLHttpRequestJson.js"));

        if (env.Global().Get(JS_XML_HTTP_REQUEST_CONSTRUCTOR_NAME).IsUndefined())
        {
            env.Global().Set(JS_XML_HTTP_REQUEST_CONSTRUCTOR_NAME, func);
        }

        JsRuntime::NativeObject::GetFromJavaScript(env).Set(JS_XML_HTTP_REQUEST_CONSTRUCTOR_NAME, func);
    }

    XMLHttpRequest::XMLHttpRequest(const Napi::CallbackInfo& info)
        : Napi::ObjectWrap<XMLHttpRequest>{info}
        , m_runtimeScheduler{JsRuntime::GetFromJavaScript(info.Env())}
        , m_parseJson{Napi::Persistent(JsRuntime::NativeObject::GetFromJavaScript(info.Env()).Get("XMLHttpRequest").As<Napi::Function>().Get(JSON_PARSER_NAME).As<Napi::Function>())}
    {
    }

    Napi::Value XMLHttpRequest::GetReadyState(const Napi::CallbackInfo&)
    {
        return Napi::Value::From(Env(), arcana::underlying_cast(m_readyState));
    }

    Napi::Value XMLHttpRequest::GetResponse(const Napi::CallbackInfo&)
    {
        if (m_readyState != ReadyState::Done || m_statusCode == 0)
        {
            return m_responseType == XMLHttpResponseType::Text ? Napi::String::New(Env(), "") : Env().Null();
        }

        if (m_responseType == XMLHttpResponseType::ArrayBuffer)
        {
            gsl::span<const std::byte> responseBuffer{m_request->ResponseBuffer()};
            auto arrayBuffer{Napi::ArrayBuffer::New(Env(), responseBuffer.size())};
            std::memcpy(arrayBuffer.Data(), responseBuffer.data(), arrayBuffer.ByteLength());
            return arrayBuffer;
        }

        const std::string_view responseString{m_request->ResponseString()};
        auto response = Napi::String::New(Env(), responseString.data(), responseString.size());
        if (m_responseType == XMLHttpResponseType::Text)
        {
            return response;
        }

        return m_parseJson.Value().Call({response});
    }

    Napi::Value XMLHttpRequest::GetResponseText(const Napi::CallbackInfo&)
    {
        if (m_readyState != ReadyState::Done || m_statusCode == 0)
        {
            return Napi::String::New(Env(), "");
        }

        // The body may legitimately contain embedded nulls: Emscripten's EXPORT_ES6 output, for
        // example, inlines the .wasm payload as a JavaScript string literal. Passing .data()
        // alone would hand a const char* to Napi and truncate at the first null, so the length
        // has to be supplied explicitly.
        const std::string_view responseString{m_request->ResponseString()};
        return Napi::String::New(Env(), responseString.data(), responseString.size());
    }

    Napi::Value XMLHttpRequest::GetResponseType(const Napi::CallbackInfo&)
    {
        return Napi::Value::From(Env(), ResponseType::EnumToString(m_responseType));
    }

    void XMLHttpRequest::SetResponseType(const Napi::CallbackInfo&, const Napi::Value& value)
    {
        if (m_sendActive)
        {
            throw Napi::Error::New(Env(), "Cannot change responseType while XMLHttpRequest is sending");
        }

        m_responseType = ResponseType::StringToEnum(value.As<Napi::String>().Utf8Value());
        m_request->ResponseType(
            m_responseType == XMLHttpResponseType::ArrayBuffer ? UrlLib::UrlResponseType::Buffer : UrlLib::UrlResponseType::String);
    }

    Napi::Value XMLHttpRequest::GetResponseURL(const Napi::CallbackInfo&)
    {
        if (m_readyState != ReadyState::Done || m_statusCode == 0)
        {
            return Napi::String::New(Env(), "");
        }

        return Napi::Value::From(Env(), m_request->ResponseUrl().data());
    }

    Napi::Value XMLHttpRequest::GetStatus(const Napi::CallbackInfo&)
    {
        return Napi::Value::From(Env(), m_statusCode);
    }

    Napi::Value XMLHttpRequest::GetStatusText(const Napi::CallbackInfo&)
    {
        // Per the XHR spec, statusText is the empty string until a response is available
        // (status 0 means UNSENT/OPENED or a network error).
        return Napi::String::New(Env(), m_statusText);
    }

    Napi::Value XMLHttpRequest::GetErrorCode(const Napi::CallbackInfo&)
    {
        // Stable symbolic token for a transport failure (e.g. "CURLE_COULDNT_CONNECT",
        // "NSURLErrorTimedOut", "AppResourceNotFound"); empty when there was no transport failure.
        return Napi::String::New(Env(), m_sendActive ? "" : std::string{m_request->ErrorSymbol()});
    }

    Napi::Value XMLHttpRequest::GetErrorDetail(const Napi::CallbackInfo&)
    {
        // Full normalized "<domain>:<symbol>(<code>): <detail>" string; empty when there was no
        // transport failure.
        return Napi::String::New(Env(), m_sendActive ? "" : std::string{m_request->ErrorString()});
    }

    Napi::Value XMLHttpRequest::GetResponseHeader(const Napi::CallbackInfo& info)
    {
        const auto headerName = info[0].As<Napi::String>().Utf8Value();
        if (m_readyState != ReadyState::Done || m_statusCode == 0)
        {
            return info.Env().Null();
        }

        const auto header = m_request->GetResponseHeader(headerName);
        return header ? Napi::Value::From(Env(), header.value()) : info.Env().Null();
    }

    Napi::Value XMLHttpRequest::GetAllResponseHeaders(const Napi::CallbackInfo&)
    {
        Napi::Object responseHeadersObject = Napi::Object::New(Env());
        if (m_readyState != ReadyState::Done || m_statusCode == 0)
        {
            return responseHeadersObject;
        }

        for (auto& iter : m_request->GetAllResponseHeaders())
        {
            auto key = Napi::String::New(Env(), iter.first);
            auto value = Napi::String::New(Env(), iter.second);
            responseHeadersObject.Set(key, value);
        }

        return responseHeadersObject;
    }

    void XMLHttpRequest::SetRequestHeader(const Napi::CallbackInfo& info)
    {
        if (m_sendActive)
        {
            throw Napi::Error::New(Env(), "Cannot change request headers while XMLHttpRequest is sending");
        }

        m_request->SetRequestHeader(info[0].As<Napi::String>().Utf8Value(), info[1].As<Napi::String>().Utf8Value());
    }

    void XMLHttpRequest::AddEventListener(const Napi::CallbackInfo& info)
    {
        const std::string eventType = info[0].As<Napi::String>().Utf8Value();
        const Napi::Function eventHandler = info[1].As<Napi::Function>();

        const auto& eventListeners = m_eventListeners[eventType];
        for (const auto& listener : eventListeners)
        {
            if (listener->Active && listener->Callback.Value() == eventHandler)
            {
                return;
            }
        }

        m_eventListeners[eventType].push_back(std::make_shared<EventListener>(eventHandler));
    }

    void XMLHttpRequest::RemoveEventListener(const Napi::CallbackInfo& info)
    {
        const std::string eventType = info[0].As<Napi::String>().Utf8Value();
        const Napi::Function eventHandler = info[1].As<Napi::Function>();
        const auto itType = m_eventListeners.find(eventType);
        if (itType != m_eventListeners.end())
        {
            auto& eventListeners = itType->second;
            for (auto it = eventListeners.begin(); it != eventListeners.end(); ++it)
            {
                if ((*it)->Active && (*it)->Callback.Value() == eventHandler)
                {
                    (*it)->Active = false;
                    eventListeners.erase(it);
                    break;
                }
            }
        }
    }

    void XMLHttpRequest::Abort(const Napi::CallbackInfo&)
    {
        if (!m_sendActive && m_readyState != ReadyState::Done)
        {
            return;
        }

        auto request = CreateRequest();
        const auto abortedSendId = ++m_sendId;
        m_statusCode = 0;
        m_statusText.clear();

        if (m_readyState == ReadyState::Done)
        {
            m_request = std::move(request);
            m_readyState = ReadyState::Unsent;
            return;
        }

        m_sendActive = false;
        m_request->Abort();
        m_request = std::move(request);

        SetReadyState(ReadyState::Done);
        if (m_sendId != abortedSendId)
        {
            return;
        }
        RaiseEvent(EventType::Abort);
        if (m_sendId != abortedSendId)
        {
            return;
        }
        RaiseEvent(EventType::LoadEnd);
        if (m_sendId == abortedSendId)
        {
            m_readyState = ReadyState::Unsent;
            m_eventListeners.clear();
        }
    }

    void XMLHttpRequest::Open(const Napi::CallbackInfo& info)
    {
        try
        {
            auto url = info[1].As<Napi::String>().Utf8Value();
            auto request = CreateRequest();
            request->Open(MethodType::StringToEnum(info[0].As<Napi::String>().Utf8Value()), url);

            if (m_sendActive)
            {
                m_request->Abort();
                m_sendActive = false;
            }

            ++m_sendId;
            m_request = std::move(request);
            m_url = std::move(url);
            m_statusCode = 0;
            m_statusText.clear();
        }
        catch (const std::exception& e)
        {
            throw Napi::Error::New(info.Env(), std::string{"Error opening URL: "} + e.what());
        }
        catch (...)
        {
            throw Napi::Error::New(info.Env(), "Unknown error opening URL");
        }

        if (m_readyState != ReadyState::Opened)
        {
            SetReadyState(ReadyState::Opened);
        }
    }

    void XMLHttpRequest::Send(const Napi::CallbackInfo& info)
    {
        if (m_readyState != ReadyState::Opened || m_sendActive)
        {
            throw Napi::Error::New(info.Env(), "XMLHttpRequest must be opened before it can be sent");
        }

        if (info.Length() > 0)
        {
            if (!info[0].IsString() && !info[0].IsUndefined() && !info[0].IsNull())
            {
                throw Napi::Error::New(info.Env(), "Only strings are supported in XMLHttpRequest body");
            }

            if (info[0].IsString())
            {
                m_request->SetRequestBody(info[0].As<Napi::String>().Utf8Value());
            }
        }

        std::string traceName = (std::ostringstream{} << "XMLHttpRequest::Send [" << m_url << "]").str();
        auto sendRegion = std::make_optional<arcana::trace_region>(traceName.c_str());

        // Keep the JS wrapper (and therefore this C++ object) alive for the
        // duration of the asynchronous request. The continuation below captures
        // `this` raw and dereferences members when the request settles; without
        // an anchor, GC may collect the wrapper while the request is in flight
        // (e.g. once the requesting script drops its reference) and the
        // continuation would then run on a freed `this`. The anchor lives in a
        // shared_ptr owned by the continuation lambda, so it is released
        // automatically once the request settles and the lambda is destroyed --
        // no member self-reference to clear. (Mirrors FileReader's anchor.)
        auto anchor = std::make_shared<Napi::ObjectReference>(Napi::Persistent(info.This().As<Napi::Object>()));
        const auto request = m_request;
        const auto sendId = ++m_sendId;
        m_sendActive = true;

        request->SendAsync()
            .then(arcana::inline_scheduler, arcana::cancellation::none(), [sendRegion{std::move(sendRegion)}]() mutable {
                sendRegion.reset();
            })
            .then(m_runtimeScheduler, arcana::cancellation::none(), [this, anchor{std::move(anchor)}, request, sendId](const arcana::expected<void, std::exception_ptr>& result) {
                if (sendId != m_sendId)
                {
                    return;
                }

                m_sendActive = false;
                // A completed HTTP response is a load even when its status is non-2xx. Status zero
                // is UrlLib's sentinel for a request that obtained no response, including a missing
                // local resource on backends that report that failure without an exception.
                const auto statusCode = arcana::underlying_cast(request->StatusCode());
                const bool failed = result.has_error() || statusCode == 0;
                m_statusCode = failed ? 0 : statusCode;
                m_statusText = failed ? "" : std::string{request->StatusText()};

                SetReadyState(ReadyState::Done);
                if (sendId != m_sendId)
                {
                    return;
                }
                if (failed)
                {
                    RaiseEvent(EventType::Error);
                }
                else
                {
                    RaiseEvent(EventType::Load);
                }
                if (sendId == m_sendId)
                {
                    RaiseEvent(EventType::LoadEnd);
                    if (sendId == m_sendId)
                    {
                        m_eventListeners.clear();
                    }
                }
            });
    }

    void XMLHttpRequest::SetReadyState(ReadyState readyState)
    {
        m_readyState = readyState;
        RaiseEvent(EventType::ReadyStateChange);
    }

    void XMLHttpRequest::RaiseEvent(const char* eventType)
    {
        std::string traceName = (std::ostringstream{} << "XMLHttpRequest::RaiseEvent [" << eventType << "] [" << m_url << "]").str();
        arcana::trace_region raiseEventRegion{traceName.c_str()};
        std::vector<std::shared_ptr<EventListener>> listeners;
        const auto it = m_eventListeners.find(eventType);
        if (it != m_eventListeners.end())
        {
            listeners = it->second;
        }

        for (const auto& listener : listeners)
        {
            if (listener->Active)
            {
                auto callback = Napi::Persistent(listener->Callback.Value());
                callback.Call({});
            }
        }
    }

    std::shared_ptr<UrlLib::UrlRequest> XMLHttpRequest::CreateRequest() const
    {
        auto request = std::make_shared<UrlLib::UrlRequest>();
        request->ResponseType(
            m_responseType == XMLHttpResponseType::ArrayBuffer ? UrlLib::UrlResponseType::Buffer : UrlLib::UrlResponseType::String);
        return request;
    }
}

namespace Babylon::Polyfills::XMLHttpRequest
{
    void BABYLON_API Initialize(Napi::Env env)
    {
        Internal::XMLHttpRequest::Initialize(env);
    }
}
