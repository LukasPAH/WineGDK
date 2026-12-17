/*
 * Xbox Game runtime Library
 *  Xodus Interopability Layer -> XodusService
 * 
 * Written by Weather
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "../../private.h"
#include "../../WineCoreUAP/Foundation/IWineAsync.hpp"
#include "Structs.h"

#include "robuffer.h"
#include <atomic>
#include <mutex>

WINE_DEFAULT_DEBUG_CHANNEL(xodus);

using namespace ABI;
using namespace ABI::Xodus;
using namespace ABI::Windows::Foundation;
using namespace ABI::Windows::Storage::Streams;

class ABI::Xodus::XodusService :
    public IXodusService
{
public:
    /* IUnknown Methods */
    HRESULT WINAPI 
    QueryInterface( REFIID iid, void **out )
    {
        TRACE( "iface %p, iid %s, out %p.\n", this, debugstr_guid( &iid ), out );

        if (!out) return E_POINTER;
        *out = nullptr;

        if ( iid == __uuidof( IUnknown ) ||
             iid == __uuidof( IInspectable ) ||
             iid == __uuidof( IAgileObject ) ||
             iid == __uuidof( IXodusService ) )
        {
            AddRef();
            *out = static_cast<IXodusService *>(this);
            return S_OK;
        }

        FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( &iid ) );
        *out = nullptr;
        return E_NOINTERFACE;
    }

    ULONG WINAPI 
    AddRef() noexcept override
    {
        ULONG curr = static_cast<ULONG>(++ref);
        TRACE( "iface %p increasing refcount to %lu.\n", this, curr );
        return curr;
    }

    ULONG WINAPI 
    Release() noexcept override
    {
        ULONG curr = static_cast<ULONG>(--ref);
        TRACE( "iface %p decreasing refcount to %lu.\n", this, curr );

        // Polymorphic classes should not be deleted.
        /*
        if ( !curr )
            delete this;
        */

        return curr;
    }

    /* IInspectable Methods */
    HRESULT WINAPI
    GetIids( ULONG *iidCount, IID **iids ) override
    {
        FIXME("iface %p, iidCount %p, iids %p stub!\n", this, iidCount, iids);
        return E_NOTIMPL;
    }

    HRESULT WINAPI
    GetRuntimeClassName( HSTRING *className ) override 
    {
        FIXME("iface %p, className %p stub!\n", this, className);
        return E_NOTIMPL;
    }

    HRESULT WINAPI
    GetTrustLevel( TrustLevel *trustLevel ) override
    {
        FIXME("iface %p, trustLevel %p stub!\n", this, trustLevel);
        return E_NOTIMPL;
    }

    /* IXodusService Methods */
    HRESULT WINAPI
    Ping( IAsyncAction **operation ) override
    {
        TRACE("operation %p.\n", operation);
        return AsyncAction::Create( static_cast<IUnknown *>(this), nullptr, PingAsync, operation );
    }

    HRESULT WINAPI
    MsaTokenRequest( const char *clientId, boolean allowUi, boolean fullTrust, IAsyncOperation<IMsaTokenResponse *> **operation ) override
    {
        auto ctx = new MsaTokenRequestContext( { clientId, allowUi, fullTrust } );
        TRACE( "clientId %s, operation %p.\n", debugstr_a( clientId ), operation );
        return AsyncOperation<IMsaTokenResponse *>::Create( static_cast<IUnknown *>(this), ctx,
                                                            MsaTokenRequestAsync, operation );
    }

    HRESULT WINAPI
    TokenAndSignatureRequest( const char *clientId, UINT32 titleId, const char *relyingParty, const char *method,
                              const char *pathAndQuery, const char *headers, const char *body, boolean forceRefresh,
                              IAsyncOperation<ITokenAndSignatureResponse *> **operation ) override
    {
        TokenAndSignatureRequestContext *ctx;
        HRESULT hr;

        TRACE( "clientId %s, titleId %#x, relyingParty %s, method %s, pathAndQuery %s, operation %p.\n",
               debugstr_a( clientId ), titleId, debugstr_a( relyingParty ), debugstr_a( method ),
               debugstr_a( pathAndQuery ), operation );

        try
        {
            ctx = new TokenAndSignatureRequestContext( { clientId, titleId, relyingParty, method, pathAndQuery,
                                                         headers, body, forceRefresh } );
        }
        catch (const std::bad_alloc &)
        {
            return E_OUTOFMEMORY;
        }
        if (FAILED(hr = AsyncOperation<ITokenAndSignatureResponse *>::Create( static_cast<IUnknown *>(this), ctx,
                                                                             TokenAndSignatureRequestAsync, operation )))
            delete ctx;
        return hr;
    }

private:
    static HRESULT WINAPI
    PingAsync( IUnknown *invoker, PVOID param, PROPVARIANT *result )
    {
        DWORD ret;
        UINT16 messageType;
        HRESULT status;
        HSTRING bufferClass;

        IXodusIPCPacket *xodusPacket = nullptr;
        IBuffer *message = nullptr;
        IBufferFactory *bufferFactory = nullptr;
        IAsyncOperation<IXodusIPCPacket *> *response;

        TRACE("invoker %p, param %p, result %p\n", invoker, param, result);

        status = WindowsCreateString( RuntimeClass_Windows_Storage_Streams_Buffer, lstrlenW( RuntimeClass_Windows_Storage_Streams_Buffer ), &bufferClass );
        if ( FAILED( status ) ) return status;

        status = RoGetActivationFactory( bufferClass, __uuidof( IBufferFactory ), (void **)&bufferFactory );
        WindowsDeleteString( bufferClass );
        if ( FAILED( status ) ) return status;

        status = bufferFactory->Create( 1, &message );
        if ( FAILED( status ) ) return status;

        // Construct a new IPC Packet
        xodusPacket = new XodusIPCPacket(
            MagicHeaderType::XML,
            1 /* PING */,
            message
        );

        xodus_ipclayer->SendRequestAsync( xodusPacket, IPC_REQUEST_TIMEOUT_MS, &response );

        ret = AsyncOperationCompletedHandler<IXodusIPCPacket *>::await_AsyncOperation( response, INFINITE );
        if ( ret )
            return E_FAIL;

        xodusPacket->Release();
        message->Release();

        // confirm that we actually PONGed
        status = response->GetResults( &xodusPacket );
        response->Release();
        if ( FAILED( status ) ) return status;
        xodusPacket->get_MessageType( &messageType );
        xodusPacket->Release();
        if ( messageType != 2 /* PONG */)
            return E_INVALIDARG;
        
        return S_OK;
    }

    static HRESULT WINAPI
    MsaTokenRequestAsync( IUnknown *invoker, PVOID param, PROPVARIANT *result )
    {
        IBufferByteAccess *requestByteAccess = nullptr, *responseByteAccess = nullptr;
        IXodusIPCPacket *requestPacket = nullptr, *responsePacket = nullptr;
        IBuffer *requestMessage = nullptr, *responseMessage = nullptr;
        auto ctx = static_cast<MsaTokenRequestContext *>(param);
        IAsyncOperation<IXodusIPCPacket *> *asyncop = nullptr;
        HSTRING_HEADER classNameHeader;
        IMsaTokenResponse *token = nullptr;
        IBufferFactory *factory;
        UINT16 messageType = 3; /* MSA_TOKEN_REQUEST */
        char *xml = nullptr;
        HSTRING className;
        BYTE *buffer;
        HRESULT hr;

        if (FAILED(hr = WindowsCreateStringReference( RuntimeClass_Windows_Storage_Streams_Buffer,
                                                      wcslen( RuntimeClass_Windows_Storage_Streams_Buffer ),
                                                      &classNameHeader, &className ))) return hr;

        if (FAILED(hr = RoGetActivationFactory( className, __uuidof( IBufferFactory ), (void **)&factory ))) return hr;
        if (FAILED(hr = xodus_xml_builder->BuildMsaTokenRequestXml( ctx->clientId, ctx->allowUi, ctx->fullTrust, &xml ))) goto cleanup;
        if (FAILED(hr = factory->Create( strlen( xml ) + 1, &requestMessage ))) goto cleanup;
        if (FAILED(hr = requestMessage->QueryInterface<IBufferByteAccess>( &requestByteAccess ))) goto cleanup;
        if (FAILED(hr = requestByteAccess->Buffer( &buffer ))) goto cleanup;
        if (FAILED(hr = requestMessage->put_Length( strlen( xml ) + 1 ))) goto cleanup;
        memcpy( buffer, xml, strlen( xml ) + 1 );

        /* Construct a new IPC Packet */
        requestPacket = new XodusIPCPacket( MagicHeaderType::XML, messageType, requestMessage );
        if (FAILED(hr = xodus_ipclayer->SendRequestAsync( requestPacket, ctx->allowUi ? INFINITE : IPC_REQUEST_TIMEOUT_MS, &asyncop )))
            goto cleanup;
        if (AsyncOperationCompletedHandler<IXodusIPCPacket *>::await_AsyncOperation( asyncop, INFINITE ))
        {
            hr = E_FAIL;
            goto cleanup;
        }

        if (FAILED(hr = asyncop->GetResults( &responsePacket ))) goto cleanup;
        if (!responsePacket)
        {
            hr = E_FAIL;
            goto cleanup;
        }
        responsePacket->get_MessageType( &messageType );
        if (messageType != 4 /* MSA_TOKEN_RESPONSE */)
        {
            hr = E_FAIL;
            goto cleanup;
        }

        responsePacket->get_Message( &responseMessage );
        if (FAILED(hr = responseMessage->QueryInterface<IBufferByteAccess>( &responseByteAccess ))) goto cleanup;
        if (FAILED(hr = responseByteAccess->Buffer( &buffer ))) goto cleanup;
        if (FAILED(hr = xodus_xml_builder->FromMsaTokenResponseXml( reinterpret_cast<char *>(buffer), &token )))
        {
            WARN( "Xodus returned no MSA token.\n" );
            goto cleanup;
        }

        result->vt = VT_UNKNOWN;
        result->punkVal = token;

    cleanup:
        if (responseByteAccess) responseByteAccess->Release();
        if (requestByteAccess) requestByteAccess->Release();
        if (responseMessage) responseMessage->Release();
        if (requestMessage) requestMessage->Release();
        if (responsePacket) responsePacket->Release();
        if (requestPacket) requestPacket->Release();
        if (asyncop) asyncop->Release();
        if (xml) free( xml );
        factory->Release();
        delete ctx;
        return hr;
    }

    static const DWORD TOKEN_REQUEST_TIMEOUT_MS = 30000;

    static HRESULT WINAPI
    TokenAndSignatureRequestAsync( IUnknown *invoker, PVOID param, PROPVARIANT *result )
    {
        static std::mutex request_lock;
        IBufferByteAccess *requestByteAccess = nullptr, *responseByteAccess = nullptr;
        IXodusIPCPacket *requestPacket = nullptr, *responsePacket = nullptr;
        IBuffer *requestMessage = nullptr, *responseMessage = nullptr;
        auto ctx = static_cast<TokenAndSignatureRequestContext *>(param);
        IAsyncOperation<IXodusIPCPacket *> *asyncop = nullptr;
        UINT16 messageType = 5;
        ITokenAndSignatureResponse *response = nullptr;
        IBufferFactory *factory = nullptr;
        HSTRING_HEADER classNameHeader;
        char *xml = nullptr;
        HSTRING className;
        SIZE_T xmlSize;
        BYTE *buffer;
        HRESULT hr;

        if (FAILED(hr = WindowsCreateStringReference( RuntimeClass_Windows_Storage_Streams_Buffer,
                                                      wcslen( RuntimeClass_Windows_Storage_Streams_Buffer ),
                                                      &classNameHeader, &className ))) goto cleanup;
        if (FAILED(hr = RoGetActivationFactory( className, __uuidof( IBufferFactory ), (void **)&factory ))) goto cleanup;
        if (FAILED(hr = xodus_xml_builder->BuildTokenAndSignatureRequestXml(
                ctx->clientId.c_str(), ctx->titleId, ctx->relyingParty.c_str(), ctx->method.c_str(),
                ctx->pathAndQuery.c_str(), ctx->headers.c_str(), ctx->body.c_str(), ctx->forceRefresh, &xml )))
            goto cleanup;
        if ((xmlSize = strlen( xml ) + 1) > 0xffff)
        {
            WARN( "Request of %Iu bytes is too large for Xodus.\n", xmlSize );
            hr = E_INVALIDARG;
            goto cleanup;
        }
        if (FAILED(hr = factory->Create( xmlSize, &requestMessage ))) goto cleanup;
        if (FAILED(hr = requestMessage->QueryInterface<IBufferByteAccess>( &requestByteAccess ))) goto cleanup;
        if (FAILED(hr = requestByteAccess->Buffer( &buffer ))) goto cleanup;
        if (FAILED(hr = requestMessage->put_Length( xmlSize ))) goto cleanup;
        memcpy( buffer, xml, xmlSize );

        requestPacket = new XodusIPCPacket( MagicHeaderType::XML, messageType, requestMessage );
        {
            const std::lock_guard<std::mutex> lock( request_lock );

            if (FAILED(hr = xodus_ipclayer->SendRequestAsync( requestPacket, TOKEN_REQUEST_TIMEOUT_MS, &asyncop )))
                goto cleanup;
            if (AsyncOperationCompletedHandler<IXodusIPCPacket *>::await_AsyncOperation( asyncop, INFINITE ))
            {
                hr = E_FAIL;
                goto cleanup;
            }
        }

        if (FAILED(hr = asyncop->GetResults( &responsePacket ))) goto cleanup;
        if (!responsePacket)
        {
            hr = E_FAIL;
            goto cleanup;
        }
        responsePacket->get_MessageType( &messageType );
        if (messageType != 6)
        {
            hr = E_FAIL;
            goto cleanup;
        }

        if (FAILED(hr = responsePacket->get_Message( &responseMessage ))) goto cleanup;
        if (FAILED(hr = responseMessage->QueryInterface<IBufferByteAccess>( &responseByteAccess ))) goto cleanup;
        if (FAILED(hr = responseByteAccess->Buffer( &buffer ))) goto cleanup;
        if (FAILED(hr = xodus_xml_builder->FromTokenAndSignatureResponseXml( reinterpret_cast<char *>(buffer), &response )))
        {
            TRACE( "Xodus has no title token for %s.\n", debugstr_a( ctx->relyingParty.c_str() ) );
            goto cleanup;
        }

        result->vt = VT_UNKNOWN;
        result->punkVal = response;

    cleanup:
        if (responseByteAccess) responseByteAccess->Release();
        if (requestByteAccess) requestByteAccess->Release();
        if (responseMessage) responseMessage->Release();
        if (requestMessage) requestMessage->Release();
        if (responsePacket) responsePacket->Release();
        if (requestPacket) requestPacket->Release();
        if (asyncop) asyncop->Release();
        if (factory) factory->Release();
        if (xml) free( xml );
        delete ctx;
        return hr;
    }

    std::atomic_long ref{ 1 };
};

static XodusService g_xodus_service;
IXodusService *xodus_service = static_cast<IXodusService*>(&g_xodus_service);
