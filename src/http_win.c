/* SPDX-License-Identifier: GPL-3.0-or-later */
/* HTTPS client on WinHTTP (system TLS, system proxy settings, no extra DLLs). */
#include "http.h"
#include "util.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <stdlib.h>
#include <string.h>

#define MAX_BODY (96u * 1024u * 1024u)

static SRWLOCK g_lock = SRWLOCK_INIT;
static HINTERNET g_session;

static wchar_t *wide(const char *s, int n)
{
	int wn = MultiByteToWideChar(CP_UTF8, 0, s, n, NULL, 0);
	wchar_t *w = malloc(((size_t)wn + 1) * sizeof(wchar_t));
	if (!w)
		return NULL;
	MultiByteToWideChar(CP_UTF8, 0, s, n, w, wn);
	w[wn] = 0;
	return w;
}

static HINTERNET session(void)
{
	AcquireSRWLockExclusive(&g_lock);
	if (!g_session) {
		g_session = WinHttpOpen(L"SONORA-OBS/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
					WINHTTP_NO_PROXY_BYPASS, 0);
		if (!g_session) /* older Windows: no automatic proxy */
			g_session = WinHttpOpen(L"SONORA-OBS/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
						WINHTTP_NO_PROXY_BYPASS, 0);
		if (g_session) {
			WinHttpSetTimeouts(g_session, 10000, 10000, 20000, 30000);
			DWORD dec = WINHTTP_DECOMPRESSION_FLAG_ALL;
			WinHttpSetOption(g_session, WINHTTP_OPTION_DECOMPRESSION, &dec, sizeof dec);
			DWORD tls = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | 0x00002000 /* TLS 1.3 where supported */;
			if (!WinHttpSetOption(g_session, WINHTTP_OPTION_SECURE_PROTOCOLS, &tls, sizeof tls)) {
				tls = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
				WinHttpSetOption(g_session, WINHTTP_OPTION_SECURE_PROTOCOLS, &tls, sizeof tls);
			}
		}
	}
	HINTERNET s = g_session;
	ReleaseSRWLockExclusive(&g_lock);
	return s;
}

void http_win_shutdown(void)
{
	AcquireSRWLockExclusive(&g_lock);
	if (g_session)
		WinHttpCloseHandle(g_session);
	g_session = NULL;
	ReleaseSRWLockExclusive(&g_lock);
}

static void fail(struct http_resp *r, const char *what)
{
	DWORD e = GetLastError();
	struct sbuf b = {0};
	if (e == ERROR_WINHTTP_TIMEOUT)
		sb_puts(&b, "The connection to Epidemic Sound timed out.");
	else if (e == ERROR_WINHTTP_NAME_NOT_RESOLVED || e == ERROR_WINHTTP_CANNOT_CONNECT)
		sb_puts(&b, "Can't reach Epidemic Sound. Check your internet connection.");
	else
		sb_printf(&b, "Network error while %s (%lu).", what, (unsigned long)e);
	r->error = sb_take(&b);
	r->status = 0;
}

bool http_win_request(void *ud, const char *method, const char *url, const char *headers, const void *body,
		      size_t body_len, struct http_resp *r)
{
	(void)ud;
	memset(r, 0, sizeof(*r));
	HINTERNET s = session();
	if (!s) {
		fail(r, "starting WinHTTP");
		return false;
	}
	wchar_t *wurl = wide(url, -1);
	URL_COMPONENTS uc;
	memset(&uc, 0, sizeof uc);
	uc.dwStructSize = sizeof uc;
	uc.dwHostNameLength = (DWORD)-1;
	uc.dwUrlPathLength = (DWORD)-1;
	uc.dwExtraInfoLength = (DWORD)-1;
	if (!wurl || !WinHttpCrackUrl(wurl, 0, 0, &uc)) {
		free(wurl);
		r->error = xstrdup("Bad URL.");
		return false;
	}
	wchar_t host[256];
	if (uc.dwHostNameLength >= 256) {
		free(wurl);
		r->error = xstrdup("Bad URL.");
		return false;
	}
	memcpy(host, uc.lpszHostName, uc.dwHostNameLength * sizeof(wchar_t));
	host[uc.dwHostNameLength] = 0;
	/* path + query */
	size_t plen = uc.dwUrlPathLength + uc.dwExtraInfoLength;
	wchar_t *path = malloc((plen + 2) * sizeof(wchar_t));
	if (!path) {
		free(wurl);
		return false;
	}
	memcpy(path, uc.lpszUrlPath, plen * sizeof(wchar_t));
	path[plen] = 0;
	if (!plen)
		wcscpy(path, L"/");
	bool secure = uc.nScheme == INTERNET_SCHEME_HTTPS;

	HINTERNET c = WinHttpConnect(s, host, uc.nPort, 0);
	wchar_t *wmethod = wide(method, -1);
	HINTERNET q = c ? WinHttpOpenRequest(c, wmethod, path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
					     secure ? WINHTTP_FLAG_SECURE : 0)
			: NULL;
	free(wmethod);
	free(path);
	free(wurl);
	bool ok = false;
	if (!q) {
		fail(r, "connecting");
		goto done;
	}
	wchar_t *wh = headers && *headers ? wide(headers, -1) : NULL;
	BOOL sent = WinHttpSendRequest(q, wh ? wh : WINHTTP_NO_ADDITIONAL_HEADERS, wh ? (DWORD)-1L : 0,
				       body_len ? (LPVOID)body : WINHTTP_NO_REQUEST_DATA, (DWORD)body_len, (DWORD)body_len, 0);
	if (wh) {
		SecureZeroMemory(wh, wcslen(wh) * sizeof(wchar_t)); /* may hold a token */
		free(wh);
	}
	if (!sent || !WinHttpReceiveResponse(q, NULL)) {
		fail(r, "sending the request");
		goto done;
	}
	DWORD status = 0, sz = sizeof status;
	WinHttpQueryHeaders(q, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status,
			    &sz, WINHTTP_NO_HEADER_INDEX);
	r->status = (int)status;
	wchar_t ct[128];
	sz = sizeof ct;
	if (WinHttpQueryHeaders(q, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX, ct, &sz,
				WINHTTP_NO_HEADER_INDEX)) {
		char a[128];
		WideCharToMultiByte(CP_UTF8, 0, ct, -1, a, sizeof a, NULL, NULL);
		r->content_type = xstrdup(a);
	}
	/* raw headers (for Mcp-Session-Id and friends) */
	sz = 0;
	WinHttpQueryHeaders(q, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, NULL, &sz,
			    WINHTTP_NO_HEADER_INDEX);
	if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && sz > 0 && sz < 256 * 1024) {
		wchar_t *raw = malloc(sz + sizeof(wchar_t));
		if (raw && WinHttpQueryHeaders(q, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, raw, &sz,
					       WINHTTP_NO_HEADER_INDEX)) {
			raw[sz / sizeof(wchar_t)] = 0;
			int an = WideCharToMultiByte(CP_UTF8, 0, raw, -1, NULL, 0, NULL, NULL);
			char *a = an > 0 ? malloc((size_t)an) : NULL;
			if (a) {
				WideCharToMultiByte(CP_UTF8, 0, raw, -1, a, an, NULL, NULL);
				r->headers = a;
			}
		}
		free(raw);
	}
	/* an MCP server may hold an event stream open after answering: stop once the answer is in */
	bool sse = r->content_type && strstr(r->content_type, "text/event-stream") != NULL;
	struct sbuf b = {0};
	for (;;) {
		DWORD avail = 0;
		if (!WinHttpQueryDataAvailable(q, &avail)) {
			sb_free(&b);
			fail(r, "downloading");
			goto done;
		}
		if (!avail)
			break;
		if (b.len + avail > MAX_BODY) {
			sb_free(&b);
			r->error = xstrdup("The download was unexpectedly large.");
			r->status = 0;
			goto done;
		}
		char tmp[65536];
		while (avail) {
			DWORD got = 0, want = avail > sizeof tmp ? (DWORD)sizeof tmp : avail;
			if (!WinHttpReadData(q, tmp, want, &got)) {
				sb_free(&b);
				fail(r, "downloading");
				goto done;
			}
			if (!got)
				break;
			sb_putn(&b, tmp, got);
			avail -= got;
		}
		if (sse && http_sse_has_response(b.s, b.len))
			break;
	}
	r->len = b.len;
	r->body = sb_take(&b);
	ok = true;
done:
	if (q)
		WinHttpCloseHandle(q);
	if (c)
		WinHttpCloseHandle(c);
	return ok;
}
