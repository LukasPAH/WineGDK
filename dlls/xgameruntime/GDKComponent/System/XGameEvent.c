/*
 * Xbox Game runtime Library
 *  GDK Component: System API -> XGameEvent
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
#include "../../util.h"

#include <bcrypt.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "wine/list.h"

WINE_DEFAULT_DEBUG_CHANNEL(gdkc);

#define EVENTS_HOST          L"vortex.data.microsoft.com"
#define EVENTS_PATH          L"/collect/v1"
#define COLLECTOR_TOKEN_URL  "https://vortex.data.microsoft.com/collect/v1"
#define EVENTS_TOKEN_URL     "https://vortex-events.xboxlive.com/"

#define MAX_EVENT_SIZE       64000
#define MAX_QUEUED_EVENTS    1000
#define MAX_EVENTS_PER_POST  100
#define MAX_POST_SIZE        (60 * 1024)
#define BATCH_DELAY_MS       2000
#define MIN_RETRY_DELAY_MS   5000
#define MAX_RETRY_DELAY_MS   (10 * 60 * 1000)
#define MAX_UPLOAD_ATTEMPTS  8
#define MAX_JSON_DEPTH       64

static const WCHAR *ACCEPT_JSON[] = { L"application/json", NULL };

struct strbuf
{
    char *data;
    SIZE_T len;
    SIZE_T size;
    BOOL failed;
};

static void strbuf_append_len( struct strbuf *buf, const char *str, SIZE_T len )
{
    SIZE_T size;
    char *data;

    if (buf->failed) return;
    if (buf->len + len + 1 > buf->size)
    {
        size = max( max( buf->size * 2, buf->len + len + 1 ), 256 );
        if (!(data = realloc( buf->data, size )))
        {
            buf->failed = TRUE;
            return;
        }
        buf->data = data;
        buf->size = size;
    }
    memcpy( buf->data + buf->len, str, len );
    buf->len += len;
    buf->data[buf->len] = 0;
}

static void strbuf_append( struct strbuf *buf, const char *str )
{
    strbuf_append_len( buf, str, strlen( str ) );
}

static void WINAPIV strbuf_printf( struct strbuf *buf, const char *format, ... )
{
    char tmp[512];
    va_list args;
    int len;

    va_start( args, format );
    len = vsnprintf( tmp, sizeof(tmp), format, args );
    va_end( args );
    if (len < 0 || (SIZE_T)len >= sizeof(tmp)) buf->failed = TRUE;
    else strbuf_append_len( buf, tmp, len );
}

static void strbuf_append_json_string( struct strbuf *buf, const char *str )
{
    const unsigned char *ptr;
    char escaped[8];

    strbuf_append_len( buf, "\"", 1 );
    for (ptr = (const unsigned char *)str; *ptr; ptr++)
    {
        if (*ptr == '"' || *ptr == '\\')
        {
            escaped[0] = '\\';
            escaped[1] = *ptr;
            strbuf_append_len( buf, escaped, 2 );
        }
        else if (*ptr < 0x20)
        {
            snprintf( escaped, sizeof(escaped), "\\u%04x", *ptr );
            strbuf_append_len( buf, escaped, 6 );
        }
        else strbuf_append_len( buf, (const char *)ptr, 1 );
    }
    strbuf_append_len( buf, "\"", 1 );
}

static BOOL json_copy_value( const char **json, struct strbuf *out, UINT depth );

static const char *json_skip_space( const char *ptr )
{
    while (*ptr == ' ' || *ptr == '\t' || *ptr == '\n' || *ptr == '\r') ptr++;
    return ptr;
}

static BOOL json_copy_string( const char **json, struct strbuf *out )
{
    const char *start = *json, *ptr = start + 1;
    int i;

    while (*ptr != '"')
    {
        if ((unsigned char)*ptr < 0x20) return FALSE;
        if (*ptr == '\\')
        {
            ptr++;
            if (*ptr == 'u')
            {
                for (i = 1; i <= 4; i++)
                    if (!isxdigit( (unsigned char)ptr[i] )) return FALSE;
                ptr += 4;
            }
            else if (!*ptr || !strchr( "\"\\/bfnrt", *ptr )) return FALSE;
        }
        ptr++;
    }
    ptr++;
    strbuf_append_len( out, start, ptr - start );
    *json = ptr;
    return TRUE;
}

static BOOL json_skip_digits( const char **json )
{
    const char *ptr = *json;

    if (*ptr < '0' || *ptr > '9') return FALSE;
    while (*ptr >= '0' && *ptr <= '9') ptr++;
    *json = ptr;
    return TRUE;
}

static BOOL json_copy_number( const char **json, struct strbuf *out )
{
    const char *start = *json, *ptr = start;

    if (*ptr == '-') ptr++;
    if (*ptr == '0') ptr++;
    else if (!json_skip_digits( &ptr )) return FALSE;
    if (*ptr == '.')
    {
        ptr++;
        if (!json_skip_digits( &ptr )) return FALSE;
    }
    if (*ptr == 'e' || *ptr == 'E')
    {
        ptr++;
        if (*ptr == '+' || *ptr == '-') ptr++;
        if (!json_skip_digits( &ptr )) return FALSE;
    }
    strbuf_append_len( out, start, ptr - start );
    *json = ptr;
    return TRUE;
}

static BOOL json_copy_literal( const char **json, struct strbuf *out, const char *literal )
{
    SIZE_T len = strlen( literal );

    if (strncmp( *json, literal, len )) return FALSE;
    strbuf_append_len( out, literal, len );
    *json += len;
    return TRUE;
}

static BOOL json_copy_object( const char **json, struct strbuf *out, UINT depth )
{
    const char *ptr = json_skip_space( *json + 1 );

    strbuf_append_len( out, "{", 1 );
    if (*ptr != '}')
    {
        for (;;)
        {
            if (*ptr != '"' || !json_copy_string( &ptr, out )) return FALSE;
            ptr = json_skip_space( ptr );
            if (*ptr != ':') return FALSE;
            strbuf_append_len( out, ":", 1 );
            ptr = json_skip_space( ptr + 1 );
            if (!json_copy_value( &ptr, out, depth + 1 )) return FALSE;
            ptr = json_skip_space( ptr );
            if (*ptr == '}') break;
            if (*ptr != ',') return FALSE;
            strbuf_append_len( out, ",", 1 );
            ptr = json_skip_space( ptr + 1 );
        }
    }
    strbuf_append_len( out, "}", 1 );
    *json = ptr + 1;
    return TRUE;
}

static BOOL json_copy_array( const char **json, struct strbuf *out, UINT depth )
{
    const char *ptr = json_skip_space( *json + 1 );

    strbuf_append_len( out, "[", 1 );
    if (*ptr != ']')
    {
        for (;;)
        {
            if (!json_copy_value( &ptr, out, depth + 1 )) return FALSE;
            ptr = json_skip_space( ptr );
            if (*ptr == ']') break;
            if (*ptr != ',') return FALSE;
            strbuf_append_len( out, ",", 1 );
            ptr = json_skip_space( ptr + 1 );
        }
    }
    strbuf_append_len( out, "]", 1 );
    *json = ptr + 1;
    return TRUE;
}

static BOOL json_copy_value( const char **json, struct strbuf *out, UINT depth )
{
    if (depth > MAX_JSON_DEPTH) return FALSE;

    switch (**json)
    {
        case '{': return json_copy_object( json, out, depth );
        case '[': return json_copy_array( json, out, depth );
        case '"': return json_copy_string( json, out );
        case 't': return json_copy_literal( json, out, "true" );
        case 'f': return json_copy_literal( json, out, "false" );
        case 'n': return json_copy_literal( json, out, "null" );
        default:  return json_copy_number( json, out );
    }
}

static BOOL json_copy_fields( const char *json, struct strbuf *out )
{
    const char *ptr;

    if (!json || !*(ptr = json_skip_space( json ))) return TRUE;
    if (*ptr != '{' || !json_copy_value( &ptr, out, 0 )) return FALSE;
    return !*json_skip_space( ptr );
}

static BOOL is_valid_event_name( const char *name )
{
    if (!isalpha( (unsigned char)*name )) return FALSE;
    while (*++name)
        if (!isalnum( (unsigned char)*name ) && *name != '_') return FALSE;
    return TRUE;
}

static void get_utc_time( char *buffer, SIZE_T size )
{
    SYSTEMTIME time;

    GetSystemTime( &time );
    snprintf( buffer, size, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ", time.wYear, time.wMonth, time.wDay,
              time.wHour, time.wMinute, time.wSecond, time.wMilliseconds );
}

static void copy_safe_chars( char *dst, SIZE_T size, const char *src, const char *fallback )
{
    SIZE_T i;

    for (i = 0; src[i] && i + 1 < size; i++)
        dst[i] = (isalnum( (unsigned char)src[i] ) || strchr( "._-", src[i] )) ? src[i] : '_';
    dst[i] = 0;
    if (!i) snprintf( dst, size, "%s", fallback );
}

static INIT_ONCE envelope_once = INIT_ONCE_STATIC_INIT;
static char envelope_epoch[24];
static char envelope_os_version[48];
static char envelope_locale[LOCALE_NAME_MAX_LENGTH];
static char envelope_app[MAX_PATH];
static LONG64 envelope_seq_num;

static BOOL WINAPI init_envelope( INIT_ONCE *once, void *param, void **context )
{
    char path[MAX_PATH], locale[LOCALE_NAME_MAX_LENGTH * 3] = "", *name;
    OSVERSIONINFOW version = { .dwOSVersionInfoSize = sizeof(version) };
    WCHAR wLocale[LOCALE_NAME_MAX_LENGTH];
    UINT64 epoch = 0;

    BCryptGenRandom( NULL, (UCHAR *)&epoch, sizeof(epoch), BCRYPT_USE_SYSTEM_PREFERRED_RNG );
    snprintf( envelope_epoch, sizeof(envelope_epoch), "%llu", (unsigned long long)epoch );

    if (GetVersionExW( &version ))
        snprintf( envelope_os_version, sizeof(envelope_os_version), "%lu.%lu.%lu", version.dwMajorVersion,
                  version.dwMinorVersion, version.dwBuildNumber );
    else strcpy( envelope_os_version, "10.0" );

    if (GetUserDefaultLocaleName( wLocale, ARRAY_SIZE(wLocale) ))
        WideCharToMultiByte( CP_UTF8, 0, wLocale, -1, locale, sizeof(locale), NULL, NULL );
    copy_safe_chars( envelope_locale, sizeof(envelope_locale), locale, "en-US" );

    if (!GetModuleFileNameA( NULL, path, sizeof(path) )) path[0] = 0;
    name = strrchr( path, '\\' );
    copy_safe_chars( envelope_app, sizeof(envelope_app), name ? name + 1 : path, "game.exe" );
    return TRUE;
}

static void append_event( struct strbuf *buf, UINT64 xuid, const char *serviceConfigId, const char *playSessionId,
                          const char *eventName, const struct strbuf *properties, const struct strbuf *measurements )
{
    unsigned long long user = xuid;
    char time[32];

    InitOnceExecuteOnce( &envelope_once, init_envelope, NULL, NULL );
    get_utc_time( time, sizeof(time) );

    strbuf_printf( buf, "{\"ver\":\"2.1\",\"name\":\"Microsoft.XboxLive.T%u.", titleId );
    strbuf_append( buf, eventName );
    strbuf_printf( buf, "\",\"time\":\"%s\",\"popSample\":100.0,\"epoch\":\"%s\",\"seqNum\":%lld,"
                   "\"iKey\":\"P-XBL-T%u\",\"flags\":514,", time, envelope_epoch,
                   (long long)InterlockedIncrement64( &envelope_seq_num ), titleId );
    strbuf_printf( buf, "\"os\":\"Windows\",\"osVer\":\"%s\",\"appId\":\"W:%s\",\"appVer\":\"1.0.0.0\",",
                   envelope_os_version, envelope_app );
    strbuf_printf( buf, "\"ext\":{\"user\":{\"ver\":\"1.0\",\"localId\":\"x:%llu\"},", user );
    strbuf_printf( buf, "\"os\":{\"ver\":\"1.0\",\"locale\":\"%s\"},", envelope_locale );
    strbuf_append( buf, "\"device\":{\"ver\":\"1.0\",\"localId\":\"\",\"deviceClass\":\"Windows.Desktop\"}," );
    strbuf_printf( buf, "\"android\":{\"ver\":\"1.0\",\"tickets\":[\"%llu\"]}},", user );

    strbuf_append( buf, "\"data\":{\"baseType\":\"Microsoft.XboxLive.InGame\",\"baseData\":{\"name\":\"" );
    strbuf_append( buf, eventName );
    strbuf_append( buf, "\",\"serviceConfigId\":" );
    strbuf_append_json_string( buf, serviceConfigId );
    strbuf_append( buf, ",\"playerSessionId\":" );
    strbuf_append_json_string( buf, playSessionId );
    strbuf_printf( buf, ",\"titleId\":\"%u\",\"userId\":\"%llu\"", titleId, user );
    if (properties->len)
    {
        strbuf_append( buf, ",\"properties\":" );
        strbuf_append_len( buf, properties->data, properties->len );
    }
    if (measurements->len)
    {
        strbuf_append( buf, ",\"measurements\":" );
        strbuf_append_len( buf, measurements->data, measurements->len );
    }
    strbuf_append( buf, "}}}" );
}

struct game_event
{
    struct list entry;
    XUserHandle user;
    UINT64 xuid;
    SIZE_T size;
    char data[];
};

static SRWLOCK events_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE events_added = CONDITION_VARIABLE_INIT;
static struct list events = LIST_INIT( events );
static UINT events_count;
static HANDLE upload_thread;
static XTaskQueueHandle token_queue;

static void free_event( struct game_event *event )
{
    IXUserImpl6_XUserCloseHandle( x_user, event->user );
    free( event );
}

static void free_events( struct list *list )
{
    struct game_event *event, *next;

    LIST_FOR_EACH_ENTRY_SAFE( event, next, list, struct game_event, entry )
    {
        list_remove( &event->entry );
        free_event( event );
    }
}

static UINT take_batch( struct list *batch )
{
    struct game_event *event, *next, *first = NULL;
    SIZE_T size = 0;
    UINT count = 0;

    LIST_FOR_EACH_ENTRY_SAFE( event, next, &events, struct game_event, entry )
    {
        if (!first) first = event;
        else if (event->xuid != first->xuid) continue;
        else if (count >= MAX_EVENTS_PER_POST || size + event->size + 2 > MAX_POST_SIZE) break;
        list_remove( &event->entry );
        list_add_tail( batch, &event->entry );
        size += event->size + 2;
        count++;
    }
    events_count -= count;
    return count;
}

static HRESULT get_token( XUserHandle user, const char *url, BOOL refresh, char **token )
{
    XUserGetTokenAndSignatureOptions options = refresh ? XUserGetTokenAndSignatureOptions_ForceRefresh
                                                       : XUserGetTokenAndSignatureOptions_None;
    XAsyncBlock async = { .queue = token_queue };
    XUserGetTokenAndSignatureData *data;
    IXThreadingImpl *xthreading;
    void *buffer = NULL;
    SIZE_T size;
    HRESULT hr;

    *token = NULL;
    if (FAILED(hr = QueryApiImpl( &CLSID_XThreadingImpl, &IID_IXThreadingImpl, (void **)&xthreading ))) return hr;
    if (FAILED(hr = IXUserImpl6_XUserGetTokenAndSignatureAsync( x_user, user, options, "POST", url, 0, NULL, 0, NULL, &async )))
        goto done;
    if (FAILED(hr = IXThreadingImpl_XAsyncGetStatus( xthreading, &async, TRUE ))) goto done;
    if (FAILED(hr = IXUserImpl6_XUserGetTokenAndSignatureResultSize( x_user, &async, &size ))) goto done;
    if (!(buffer = malloc( size )))
    {
        hr = E_OUTOFMEMORY;
        goto done;
    }
    if (FAILED(hr = IXUserImpl6_XUserGetTokenAndSignatureResult( x_user, &async, size, buffer, &data, NULL ))) goto done;
    if (!(*token = malloc( data->tokenSize + 1 )))
    {
        hr = E_OUTOFMEMORY;
        goto done;
    }
    memcpy( *token, data->token, data->tokenSize );
    (*token)[data->tokenSize] = 0;

done:
    free( buffer );
    IXThreadingImpl_Release( xthreading );
    return hr;
}

static void log_response( const UCHAR *response, SIZE_T size, UINT count )
{
    SIZE_T len = response ? min( size, 255 ) : 0;
    const char *rejected;
    char text[256];

    if (len) memcpy( text, response, len );
    text[len] = 0;
    if ((rejected = strstr( text, "\"rej\":" )) && strtoul( rejected + 6, NULL, 10 ))
        WARN( "The collector rejected events from a post of %u: %s.\n", count, debugstr_a( text ) );
    else
        TRACE( "Posted %u events, collector response %s.\n", count, debugstr_a( text ) );
}

static HRESULT upload_batch( struct list *batch, UINT count, BOOL refresh )
{
    struct game_event *first = LIST_ENTRY( list_head( batch ), struct game_event, entry ), *event;
    char *collectorToken = NULL, *eventsToken = NULL, time[32];
    struct strbuf body = {0}, headers = {0};
    UCHAR *response = NULL;
    SIZE_T responseSize = 0;
    WCHAR *wHeaders = NULL;
    int wHeadersLen;
    HRESULT hr;

    if (FAILED(hr = get_token( first->user, COLLECTOR_TOKEN_URL, refresh, &collectorToken )) ||
        FAILED(hr = get_token( first->user, EVENTS_TOKEN_URL, refresh, &eventsToken )))
    {
        WARN( "Failed to get a token for event upload, hr %#lx.\n", hr );
        goto done;
    }

    LIST_FOR_EACH_ENTRY( event, batch, struct game_event, entry )
    {
        if (body.len) strbuf_append_len( &body, "\r\n", 2 );
        strbuf_append_len( &body, event->data, event->size );
    }

    get_utc_time( time, sizeof(time) );
    strbuf_append( &headers, "Content-Type: application/x-json-stream; charset=utf-8\r\nX-UploadTime: " );
    strbuf_append( &headers, time );
    strbuf_append( &headers, "\r\nX-AuthXToken: " );
    strbuf_append( &headers, collectorToken );
    strbuf_printf( &headers, "\r\nX-Tickets: \"%llu\"=\"x:", (unsigned long long)first->xuid );
    strbuf_append( &headers, eventsToken );
    strbuf_append( &headers, "\"\r\n" );
    if (body.failed || headers.failed)
    {
        hr = E_OUTOFMEMORY;
        goto done;
    }
    if (!(wHeadersLen = MultiByteToWideChar( CP_UTF8, 0, headers.data, -1, NULL, 0 )) ||
        !(wHeaders = malloc( wHeadersLen * sizeof(WCHAR) )))
    {
        hr = E_OUTOFMEMORY;
        goto done;
    }
    MultiByteToWideChar( CP_UTF8, 0, headers.data, -1, wHeaders, wHeadersLen );

    TRACE( "Posting %u events for user %llu: %s\n", count, (unsigned long long)first->xuid, debugstr_a( body.data ) );
    if (SUCCEEDED(hr = http_request( L"POST", EVENTS_HOST, EVENTS_PATH, body.data, wHeaders, ACCEPT_JSON,
                                     &response, &responseSize )))
        log_response( response, responseSize, count );

done:
    free( response );
    free( wHeaders );
    free( headers.data );
    free( body.data );
    free( eventsToken );
    free( collectorToken );
    return hr;
}

static DWORD WINAPI upload_thread_proc( void *param )
{
    struct list batch = LIST_INIT( batch );
    DWORD delay = BATCH_DELAY_MS;
    IXThreadingImpl *xthreading;
    UINT attempts = 0, count;
    HRESULT hr;

    SetThreadDescription( GetCurrentThread(), L"wine_xgameevent_upload" );

    if (SUCCEEDED(QueryApiImpl( &CLSID_XThreadingImpl, &IID_IXThreadingImpl, (void **)&xthreading )))
    {
        if (FAILED(hr = IXThreadingImpl_XTaskQueueCreate( xthreading, XTaskQueueDispatchMode_ThreadPool,
                                                          XTaskQueueDispatchMode_ThreadPool, &token_queue )))
            WARN( "Failed to create a task queue, hr %#lx; using the process queue.\n", hr );
        IXThreadingImpl_Release( xthreading );
    }

    for (;;)
    {
        AcquireSRWLockExclusive( &events_lock );
        while (list_empty( &events )) SleepConditionVariableSRW( &events_added, &events_lock, INFINITE, 0 );
        ReleaseSRWLockExclusive( &events_lock );

        Sleep( delay );

        AcquireSRWLockExclusive( &events_lock );
        count = take_batch( &batch );
        ReleaseSRWLockExclusive( &events_lock );
        if (!count) continue;

        hr = upload_batch( &batch, count, attempts > 0 );
        if (SUCCEEDED(hr) || ++attempts >= MAX_UPLOAD_ATTEMPTS)
        {
            if (FAILED(hr)) WARN( "Dropping %u events after %u failed uploads, hr %#lx.\n", count, attempts, hr );
            free_events( &batch );
            attempts = 0;
            delay = BATCH_DELAY_MS;
        }
        else
        {
            AcquireSRWLockExclusive( &events_lock );
            list_move_head( &events, &batch );
            events_count += count;
            ReleaseSRWLockExclusive( &events_lock );
            delay = min( MIN_RETRY_DELAY_MS << (attempts - 1), MAX_RETRY_DELAY_MS );
        }
    }

    return 0;
}

static void queue_event( struct game_event *event )
{
    struct game_event *dropped = NULL;
    HMODULE module;

    AcquireSRWLockExclusive( &events_lock );
    if (events_count >= MAX_QUEUED_EVENTS)
    {
        dropped = LIST_ENTRY( list_head( &events ), struct game_event, entry );
        list_remove( &dropped->entry );
        events_count--;
    }
    list_add_tail( &events, &event->entry );
    events_count++;

    if (!upload_thread)
    {
        if (!GetModuleHandleExW( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                                 (const WCHAR *)upload_thread_proc, &module ) ||
            !(upload_thread = CreateThread( NULL, 0, upload_thread_proc, NULL, 0, NULL )))
            WARN( "Failed to start the event upload thread, error %lu.\n", GetLastError() );
    }
    WakeConditionVariable( &events_added );
    ReleaseSRWLockExclusive( &events_lock );

    if (dropped)
    {
        WARN( "More than %u events are waiting for upload, dropping the oldest.\n", MAX_QUEUED_EVENTS );
        free_event( dropped );
    }
}

struct x_game_event
{
    IXGameEventImpl IXGameEventImpl_iface;
    LONG ref;
};

static inline struct x_game_event *impl_from_IXGameEventImpl( IXGameEventImpl *iface )
{
    return CONTAINING_RECORD( iface, struct x_game_event, IXGameEventImpl_iface );
}

static HRESULT WINAPI x_game_event_QueryInterface( IXGameEventImpl *iface, REFIID iid, void **out )
{
    struct x_game_event *impl = impl_from_IXGameEventImpl( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) ||
        IsEqualGUID( iid, &IID_IXGameEventImpl ))
    {
        IXGameEventImpl_AddRef( *out = &impl->IXGameEventImpl_iface );
        return S_OK;
    }

    FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI x_game_event_AddRef( IXGameEventImpl *iface )
{
    struct x_game_event *impl = impl_from_IXGameEventImpl( iface );
    ULONG ref = InterlockedIncrement( &impl->ref );
    TRACE( "iface %p increasing refcount to %lu.\n", iface, ref );
    return ref;
}

static ULONG WINAPI x_game_event_Release( IXGameEventImpl *iface )
{
    struct x_game_event *impl = impl_from_IXGameEventImpl( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );
    TRACE( "iface %p decreasing refcount to %lu.\n", iface, ref );
    return ref;
}

static HRESULT WINAPI x_game_event_XGameEventWrite( IXGameEventImpl *iface, XUserHandle user, const char *serviceConfigId,
                                                   const char *playSessionId, const char *eventName,
                                                   const char *dimensionsJson, const char *measurementsJson )
{
    struct strbuf properties = {0}, measurements = {0}, line = {0};
    struct game_event *event;
    UINT64 xuid;
    HRESULT hr;

    TRACE( "iface %p, user %p, serviceConfigId %s, playSessionId %s, eventName %s, dimensionsJson %s, measurementsJson %s.\n",
           iface, user, debugstr_a( serviceConfigId ), debugstr_a( playSessionId ), debugstr_a( eventName ),
           debugstr_a( dimensionsJson ), debugstr_a( measurementsJson ) );

    if (!user || !serviceConfigId || !*serviceConfigId || !playSessionId || !eventName ||
        !is_valid_event_name( eventName ))
        return E_INVALIDARG;
    if (!titleId)
    {
        WARN( "No TitleId in MicrosoftGame.config, can't name the event.\n" );
        return E_FAIL;
    }

    if (!json_copy_fields( dimensionsJson, &properties ) || !json_copy_fields( measurementsJson, &measurements ))
    {
        WARN( "Event %s has dimensions or measurements that aren't a JSON object.\n", debugstr_a( eventName ) );
        hr = E_INVALIDARG;
        goto done;
    }
    if (properties.failed || measurements.failed)
    {
        hr = E_OUTOFMEMORY;
        goto done;
    }
    if (FAILED(hr = IXUserImpl6_XUserGetId( x_user, user, &xuid ))) goto done;

    append_event( &line, xuid, serviceConfigId, playSessionId, eventName, &properties, &measurements );
    if (line.failed)
    {
        hr = E_OUTOFMEMORY;
        goto done;
    }
    if (line.len > MAX_EVENT_SIZE)
    {
        WARN( "Event %s is %Iu bytes, more than the collector takes.\n", debugstr_a( eventName ), line.len );
        hr = E_INVALIDARG;
        goto done;
    }

    if (!(event = malloc( offsetof( struct game_event, data[line.len + 1] ) )))
    {
        hr = E_OUTOFMEMORY;
        goto done;
    }
    if (FAILED(hr = IXUserImpl6_XUserDuplicateHandle( x_user, user, &event->user )))
    {
        free( event );
        goto done;
    }
    event->xuid = xuid;
    event->size = line.len;
    memcpy( event->data, line.data, line.len + 1 );
    queue_event( event );

done:
    free( line.data );
    free( measurements.data );
    free( properties.data );
    return hr;
}

static const struct IXGameEventImplVtbl x_game_event_vtbl =
{
    x_game_event_QueryInterface,
    x_game_event_AddRef,
    x_game_event_Release,
    /* IXGameEventImpl methods */
    x_game_event_XGameEventWrite,
};

static struct x_game_event x_game_event =
{
    {&x_game_event_vtbl},
    0,
};

IXGameEventImpl *x_game_event_impl = &x_game_event.IXGameEventImpl_iface;
