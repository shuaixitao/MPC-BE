/*
 * (C) 2026 see Authors.txt
 *
 * This file is part of MPC-BE.
 *
 * MPC-BE is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * MPC-BE is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#include "stdafx.h"
#include <thread>
#include <cwctype>
#include <initializer_list>
#include <utility>
#include "OnlineSubtitlesDlg.h"
#include "DSUtil/HTTPAsync.h"
// winhttp.h must come after wininet.h (pulled in by HTTPAsync.h):
// included first, it suppresses INTERNET_SCHEME_* from wininet.h.
#include <winhttp.h>

#pragma comment(lib, "winhttp.lib")
#include "DSUtil/FileHandle.h"
#include "DSUtil/text.h"
#include "rapidjsonHelper.h"
#include "controls/DarkTheme.h"

// Online subtitle search via Assrt (assrt.net) and SubDL (subdl.com).
// Both providers are queried over their public JSON APIs; only directly
// downloadable subtitle files are used (no zip/rar extraction).

namespace {

constexpr UINT WM_ONLINESUB_SEARCH_DONE = WM_APP + 0x4F1;
constexpr UINT WM_ONLINESUB_DOWNLOAD_DONE = WM_APP + 0x4F2;
constexpr size_t MAX_API_RESPONSE = 8 * 1024 * 1024;
constexpr size_t MAX_SUBTITLE_FILE = 32 * 1024 * 1024;
constexpr int MAX_RESULTS = 30;
constexpr int MAX_FILES_PER_ITEM = 5;

const wchar_t* const SUB_EXTS[] = { L"srt", L"ass", L"ssa", L"sub", L"vtt", L"sup", L"smi", L"idx" };

CStringW Trimmed(CStringW str)
{
	str.Trim();
	return str;
}

CStringW FileExtLower(const CStringW& name)
{
	const int dot = name.ReverseFind(L'.');
	if (dot < 0 || dot == name.GetLength() - 1) {
		return CStringW();
	}
	CStringW ext = name.Mid(dot + 1);
	// strip any query/fragment part
	const int q = ext.FindOneOf(L"?#");
	if (q >= 0) {
		ext.Truncate(q);
	}
	ext.MakeLower();
	return ext;
}

bool IsSubtitleFileName(const CStringW& name)
{
	const CStringW ext = FileExtLower(name);
	for (const auto* e : SUB_EXTS) {
		if (ext == e) {
			return true;
		}
	}
	return false;
}

CStringW PercentEncode(const CStringW& str)
{
	const CStringA utf8 = WStrToUTF8(str);
	CStringW out;
	for (int i = 0; i < utf8.GetLength(); i++) {
		const unsigned char c = static_cast<unsigned char>(utf8[i]);
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
				|| c == '-' || c == '_' || c == '.' || c == '~') {
			out += static_cast<wchar_t>(c);
		} else {
			out.AppendFormat(L"%%%02X", c);
		}
	}
	return out;
}

// Percent-encode a URL path that may contain raw non-ASCII characters.
// Already percent-encoded paths are left untouched.
CStringW EncodeUrlPathIfNeeded(const CStringW& path)
{
	if (path.Find(L'%') >= 0) {
		return path;
	}
	CStringW out;
	CStringW segment;
	auto flush = [&]() {
		if (!segment.IsEmpty()) {
			out += PercentEncode(segment);
			segment.Empty();
		}
	};
	for (int i = 0; i < path.GetLength(); i++) {
		const wchar_t c = path[i];
		if (c == L'/') {
			flush();
			out += c;
		} else {
			segment += c;
		}
	}
	flush();
	return out;
}

// A full browser UA: some front-end devices answer a bare
// "Mozilla/5.0" with a non-HTTP block page.
const wchar_t* const BROWSER_UA =
	L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
	L"(KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";

// Diagnostics for an API request, shown in the status line so a
// screenshot is enough to tell connection failure / HTTP status /
// API error / parse failure apart, and which channel was tried.
struct HttpDiag {
	DWORD httpStatus = 0;
	DWORD winError = 0;
	bool parseError = false;
	CStringW channel; // e.g. L"https/winhttp"; empty = legacy format

	CStringW Describe() const
	{
		CStringW out;
		if (!channel.IsEmpty()) {
			if (winError != 0) {
				out.Format(L"%s %lu", channel.GetString(), winError);
			} else if (httpStatus != 0) {
				out.Format(L"%s HTTP %lu%s", channel.GetString(), httpStatus,
						   parseError ? L" parse" : L"");
			} else {
				out = channel + L" no-response";
			}
		} else if (winError != 0) {
			out.Format(L"WinInet %lu", winError);
		} else if (httpStatus != 0) {
			out.Format(L"HTTP %lu", httpStatus);
			if (parseError) {
				out += L", JSON parse error";
			}
		} else {
			out = L"no response";
		}
		return out;
	}
};

// Raw GET via WinInet. Returns true when the server answered (any
// HTTP status; the body is in `data`), false on transport failure.
bool WinInetGetRaw(const CStringW& url, bool direct, const CStringW& extraHeaders,
				   size_t maxSize, std::vector<BYTE>& data, HttpDiag& diag)
{
	data.clear();
	CUrlParser parser;
	if (!parser.Parse(url)) {
		diag.winError = ERROR_INVALID_PARAMETER;
		return false;
	}
	const bool secure = parser.GetScheme() == INTERNET_SCHEME_HTTPS;
	HINTERNET hSession = ::InternetOpenW(BROWSER_UA,
										 direct ? INTERNET_OPEN_TYPE_DIRECT
												: INTERNET_OPEN_TYPE_PRECONFIG,
										 nullptr, nullptr, 0);
	if (!hSession) {
		diag.winError = ::GetLastError();
		return false;
	}
	DWORD timeout = 8000;
	::InternetSetOptionW(hSession, INTERNET_OPTION_CONNECT_TIMEOUT, &timeout, sizeof(timeout));
	::InternetSetOptionW(hSession, INTERNET_OPTION_SEND_TIMEOUT, &timeout, sizeof(timeout));
	timeout = 12000;
	::InternetSetOptionW(hSession, INTERNET_OPTION_RECEIVE_TIMEOUT, &timeout, sizeof(timeout));

	bool ok = false;
	HINTERNET hConnect = ::InternetConnectW(hSession, parser.GetHostName(),
											parser.GetPortNumber(), nullptr, nullptr,
											INTERNET_SERVICE_HTTP, 0, 0);
	if (!hConnect) {
		diag.winError = ::GetLastError();
	} else {
		const CStringW path = CStringW(parser.GetUrlPath()) + CStringW(parser.GetExtraInfo());
		DWORD flags = INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE;
		if (secure) {
			flags |= INTERNET_FLAG_SECURE;
		}
		HINTERNET hRequest = ::HttpOpenRequestW(hConnect, L"GET", path, L"HTTP/1.1",
												nullptr, nullptr, flags, 0);
		if (!hRequest) {
			diag.winError = ::GetLastError();
		} else {
			const CStringW headers = extraHeaders
									 + L"Accept: application/json, */*\r\n"
									   L"Accept-Encoding: identity\r\n";
			if (!::HttpSendRequestW(hRequest, headers, headers.GetLength(), nullptr, 0)) {
				diag.winError = ::GetLastError();
			} else {
				DWORD statusLen = sizeof(diag.httpStatus);
				::HttpQueryInfoW(hRequest, HTTP_QUERY_FLAG_NUMBER | HTTP_QUERY_STATUS_CODE,
								 &diag.httpStatus, &statusLen, nullptr);
				BYTE buffer[64 * 1024];
				ok = true;
				for (;;) {
					DWORD read = 0;
					if (!::InternetReadFile(hRequest, buffer, sizeof(buffer), &read)) {
						diag.winError = ::GetLastError();
						ok = false;
						break;
					}
					if (read == 0) {
						break;
					}
					if (data.size() + read > maxSize) {
						diag.parseError = true;
						ok = false;
						break;
					}
					data.insert(data.end(), buffer, buffer + read);
				}
			}
			::InternetCloseHandle(hRequest);
		}
		::InternetCloseHandle(hConnect);
	}
	::InternetCloseHandle(hSession);
	return ok;
}

// Raw GET via WinHTTP, a different stack from WinInet: it parses
// chunked responses and handles proxies differently, which matters
// for api.assrt.net (nginx, chunked, no Content-Length) where
// WinInet on some machines fails with ERROR_HTTP_INVALID_SERVER_RESPONSE
// (12152) even though the server answers normally. `accessType` is
// WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY (system/per-user proxy settings)
// or WINHTTP_ACCESS_TYPE_NO_PROXY (direct).
bool WinHttpGetRaw(const CStringW& url, DWORD accessType, const CStringW& extraHeaders,
				   size_t maxSize, std::vector<BYTE>& data, HttpDiag& diag)
{
	data.clear();
	CUrlParser parser;
	if (!parser.Parse(url)) {
		diag.winError = ERROR_INVALID_PARAMETER;
		return false;
	}
	const bool secure = parser.GetScheme() == INTERNET_SCHEME_HTTPS;
	HINTERNET hSession = ::WinHttpOpen(BROWSER_UA, accessType,
									   WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (!hSession) {
		diag.winError = ::GetLastError();
		return false;
	}
	::WinHttpSetTimeouts(hSession, 6000, 8000, 8000, 12000);

	bool ok = false;
	HINTERNET hConnect = ::WinHttpConnect(hSession, parser.GetHostName(),
										  parser.GetPortNumber(), 0);
	if (!hConnect) {
		diag.winError = ::GetLastError();
	} else {
		const CStringW path = CStringW(parser.GetUrlPath()) + CStringW(parser.GetExtraInfo());
		static const wchar_t* acceptTypes[] = { L"application/json", L"*/*", nullptr };
		HINTERNET hRequest = ::WinHttpOpenRequest(hConnect, L"GET", path, nullptr,
												  WINHTTP_NO_REFERER, acceptTypes,
												  secure ? WINHTTP_FLAG_SECURE : 0);
		if (!hRequest) {
			diag.winError = ::GetLastError();
		} else {
			DWORD decompression = WINHTTP_DECOMPRESSION_FLAG_GZIP
								  | WINHTTP_DECOMPRESSION_FLAG_DEFLATE;
			::WinHttpSetOption(hRequest, WINHTTP_OPTION_DECOMPRESSION,
							   &decompression, sizeof(decompression));
			const CStringW headers = extraHeaders
									 + L"Accept: application/json, */*\r\n"
									   L"Accept-Encoding: gzip, deflate\r\n";
			if (!::WinHttpSendRequest(hRequest, headers, headers.GetLength(),
									  WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
				diag.winError = ::GetLastError();
			} else if (!::WinHttpReceiveResponse(hRequest, nullptr)) {
				diag.winError = ::GetLastError();
			} else {
				DWORD statusLen = sizeof(diag.httpStatus);
				::WinHttpQueryHeaders(hRequest,
									  WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
									  WINHTTP_HEADER_NAME_BY_INDEX, &diag.httpStatus,
									  &statusLen, WINHTTP_NO_HEADER_INDEX);
				BYTE buffer[64 * 1024];
				ok = true;
				for (;;) {
					DWORD read = 0;
					if (!::WinHttpReadData(hRequest, buffer, sizeof(buffer), &read)) {
						diag.winError = ::GetLastError();
						ok = false;
						break;
					}
					if (read == 0) {
						break;
					}
					if (data.size() + read > maxSize) {
						diag.parseError = true;
						ok = false;
						break;
					}
					data.insert(data.end(), buffer, buffer + read);
				}
			}
			::WinHttpCloseHandle(hRequest);
		}
		::WinHttpCloseHandle(hConnect);
	}
	::WinHttpCloseHandle(hSession);
	return ok;
}

enum class ApiChannel {
	WinHttpAutoProxy,
	WinInetPreconfig,
	WinHttpDirect,
	WinInetDirect,
};

const wchar_t* ChannelLabel(ApiChannel channel)
{
	switch (channel) {
	case ApiChannel::WinHttpAutoProxy: return L"winhttp-proxy";
	case ApiChannel::WinInetPreconfig: return L"wininet";
	case ApiChannel::WinHttpDirect:    return L"winhttp";
	case ApiChannel::WinInetDirect:    return L"direct";
	}
	return L"?";
}

// GET a JSON API endpoint over one channel. Unlike CHTTPAsync (built
// for media streaming, it fails on any non-200 and discards the
// body), this returns the parsed body even for HTTP error statuses:
// Assrt answers API errors such as an invalid token with HTTP 400
// plus a JSON error body, which must not be misreported as a network
// failure. Returns false only on transport or JSON parse failure.
bool HttpApiGetJsonChannel(const CStringW& url, ApiChannel channel,
						   rapidjson::Document& json, HttpDiag& diag,
						   bool connectionClose = false)
{
	diag = HttpDiag();
	// Assrt requests ask the server/proxy to close after responding:
	// with chunked bodies and no Content-Length, a reused or
	// half-closed connection through a TUN-mode proxy is one way to
	// get a response WinInet cannot parse (12152).
	const CStringW extraHeaders = connectionClose ? L"Connection: close\r\n" : CStringW();
	std::vector<BYTE> data;
	bool answered = false;
	switch (channel) {
	case ApiChannel::WinHttpAutoProxy:
		answered = WinHttpGetRaw(url, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
								 extraHeaders, MAX_API_RESPONSE, data, diag);
		break;
	case ApiChannel::WinHttpDirect:
		answered = WinHttpGetRaw(url, WINHTTP_ACCESS_TYPE_NO_PROXY,
								 extraHeaders, MAX_API_RESPONSE, data, diag);
		break;
	case ApiChannel::WinInetPreconfig:
		answered = WinInetGetRaw(url, false, extraHeaders, MAX_API_RESPONSE, data, diag);
		break;
	case ApiChannel::WinInetDirect:
		answered = WinInetGetRaw(url, true, extraHeaders, MAX_API_RESPONSE, data, diag);
		break;
	}
	if (!answered) {
		return false;
	}
	data.push_back(0);
	if (json.Parse(reinterpret_cast<const char*>(data.data())).HasParseError()) {
		diag.parseError = true;
		return false;
	}
	return true;
}

// Default single-channel variant (WinInet with system proxy settings).
// SubDL works over this channel; do not change its behaviour.
bool HttpApiGetJson(const CStringW& url, rapidjson::Document& json, HttpDiag& diag)
{
	return HttpApiGetJsonChannel(url, ApiChannel::WinInetPreconfig, json, diag);
}

bool HttpGet(const CStringW& url, const CStringW& headers, std::vector<BYTE>& out, size_t maxSize)
{
	out.clear();
	CHTTPAsync http;
	const CStringW allHeaders = headers + L"Accept-Encoding: identity\r\n";
	if (SUCCEEDED(http.Connect(url, http::connectTimeout, allHeaders))) {
		if (http.IsCompressed() && http.GetLenght() > 0 && http.GetLenght() <= maxSize) {
			if (http.GetUncompressed(out) && !out.empty() && out.size() <= maxSize) {
				return true;
			}
			out.clear();
		} else {
			BYTE buffer[64 * 1024];
			for (;;) {
				DWORD dwSizeRead = 0;
				const HRESULT hr = http.Read(buffer, sizeof(buffer), dwSizeRead, http::readTimeout);
				if (hr != S_OK || dwSizeRead == 0) {
					break;
				}
				if (out.size() + dwSizeRead > maxSize) {
					out.clear();
					break;
				}
				out.insert(out.end(), buffer, buffer + dwSizeRead);
			}
			if (!out.empty()) {
				return true;
			}
		}
	}

	// Fallback: WinHTTP (direct, then automatic proxy), plus an https
	// upgrade attempt for plain-http URLs. Assrt file URLs are
	// rewritten to http://api.assrt.net, the same host whose API
	// answers WinInet with 12152 on some machines.
	std::vector<CStringW> urls;
	urls.push_back(url);
	if (url.Left(7) == L"http://") {
		urls.push_back(L"https://" + url.Mid(7));
	}
	for (const auto& candidate : urls) {
		for (const DWORD accessType : { WINHTTP_ACCESS_TYPE_NO_PROXY,
										WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY }) {
			HttpDiag diag;
			std::vector<BYTE> data;
			if (WinHttpGetRaw(candidate, accessType, headers, maxSize, data, diag)
					&& diag.httpStatus >= 200 && diag.httpStatus < 300
					&& !data.empty()) {
				out = std::move(data);
				return true;
			}
		}
	}
	out.clear();
	return false;
}

CStringW JsonStr(const rapidjson::Value& obj, const char* name)
{
	CStringW value;
	if (obj.IsObject()) {
		getJsonValue(obj, name, value);
	}
	return value;
}

int JsonInt(const rapidjson::Value& obj, const char* name, int def = -1)
{
	int value = def;
	if (obj.IsObject()) {
		getJsonValue(obj, name, value);
	}
	return value;
}

// Collect values of a JSON member that may be an array or a single object
// (Assrt sometimes returns a single object instead of an array).
std::vector<const rapidjson::Value*> JsonArrayOrSingle(const rapidjson::Value& obj, const char* name)
{
	std::vector<const rapidjson::Value*> result;
	if (!obj.IsObject()) {
		return result;
	}
	const auto it = obj.FindMember(name);
	if (it == obj.MemberEnd()) {
		return result;
	}
	if (it->value.IsArray()) {
		for (const auto& v : it->value.GetArray()) {
			result.push_back(&v);
		}
	} else if (it->value.IsObject()) {
		result.push_back(&it->value);
	}
	return result;
}

CStringW CleanTitle(CStringW str)
{
	for (int i = 0; i < str.GetLength(); i++) {
		const wchar_t c = str[i];
		if (c == L'.' || c == L'_' || c == L'[' || c == L']' || c == L'(' || c == L')') {
			str.SetAt(i, L' ');
		}
	}
	// collapse whitespace
	CStringW out;
	bool lastSpace = true;
	for (int i = 0; i < str.GetLength(); i++) {
		const wchar_t c = str[i];
		if (c == L' ' || c == L'\t') {
			if (!lastSpace) {
				out += L' ';
				lastSpace = true;
			}
		} else {
			out += c;
			lastSpace = false;
		}
	}
	out.Trim();
	while (!out.IsEmpty() && out[out.GetLength() - 1] == L'-') {
		out.Truncate(out.GetLength() - 1);
		out.Trim();
	}
	return out;
}

// Find an NxNN tag (e.g. "1x04"); returns its position or -1.
// Guards against resolutions (1920x1080, 720x480: the season part is
// longer than two digits) and codec tags (x264: no digits before 'x').
int FindNxNN(const CStringW& str, int& season, int& episode)
{
	const int len = str.GetLength();
	for (int i = 0; i < len; i++) {
		if (!iswdigit(str[i]) || (i > 0 && iswdigit(str[i - 1]))) {
			continue;
		}
		int j = i;
		int s = 0, sDigits = 0;
		while (j < len && iswdigit(str[j])) {
			s = s * 10 + (str[j] - L'0');
			j++;
			sDigits++;
		}
		if (sDigits > 2 || s < 1 || j >= len || (str[j] != L'x' && str[j] != L'X')) {
			continue;
		}
		j++;
		int e = 0, eDigits = 0;
		while (j < len && iswdigit(str[j])) {
			e = e * 10 + (str[j] - L'0');
			j++;
			eDigits++;
		}
		if (eDigits < 2 || eDigits > 3) {
			continue;
		}
		season = s;
		episode = e;
		return i;
	}
	return -1;
}

// Find an SxxEyy tag; returns its position or -1.
int FindSxxEyy(const CStringW& str, int& season, int& episode)
{
	const int len = str.GetLength();
	for (int i = 0; i + 3 < len; i++) {
		const wchar_t c = str[i];
		if (c != L'S' && c != L's') {
			continue;
		}
		int j = i + 1;
		int s = 0, sDigits = 0;
		while (j < len && sDigits < 2 && iswdigit(str[j])) {
			s = s * 10 + (str[j] - L'0');
			j++;
			sDigits++;
		}
		if (sDigits == 0) {
			continue;
		}
		while (j < len && (str[j] == L' ' || str[j] == L'.' || str[j] == L'_' || str[j] == L'-')) {
			j++;
		}
		if (j >= len || (str[j] != L'E' && str[j] != L'e')) {
			continue;
		}
		j++;
		int e = 0, eDigits = 0;
		while (j < len && eDigits < 3 && iswdigit(str[j])) {
			e = e * 10 + (str[j] - L'0');
			j++;
			eDigits++;
		}
		if (eDigits == 0) {
			continue;
		}
		season = s;
		episode = e;
		return i;
	}
	return -1;
}

// Find a season/episode tag in either SxxEyy or NxNN form, whichever
// comes first; returns its position or -1.
int FindSeasonEpisode(const CStringW& str, int& season, int& episode)
{
	int s1 = -1, e1 = -1, s2 = -1, e2 = -1;
	const int posSxx = FindSxxEyy(str, s1, e1);
	const int posNx = FindNxNN(str, s2, e2);
	if (posNx >= 0 && (posSxx < 0 || posNx < posSxx)) {
		season = s2;
		episode = e2;
		return posNx;
	}
	if (posSxx >= 0) {
		season = s1;
		episode = e1;
		return posSxx;
	}
	return -1;
}

bool MatchesEpisode(const CStringW& name, int season, int episode)
{
	int s = -1, e = -1;
	return FindSeasonEpisode(name, s, e) >= 0 && s == season && e == episode;
}

// Parse a video file name (without extension) or a user-typed search
// query into title / season / episode / year. Episode titles and
// quality tags after the season/episode tag are dropped, so e.g.
// "The Vampire Diaries 1x04 Family Ties" yields title
// "The Vampire Diaries", season 1, episode 4.
OnlineSubtitleParsedName ParseNameText(const CStringW& name)
{
	OnlineSubtitleParsedName parsed;

	int season = -1, episode = -1;
	const int sePos = FindSeasonEpisode(name, season, episode);
	if (sePos >= 0) {
		parsed.titleOnly = CleanTitle(name.Left(sePos));
		parsed.season = season;
		parsed.episode = episode;
		parsed.query.Format(L"%s S%02dE%02d", parsed.titleOnly.GetString(), season, episode);
		parsed.query.Trim();
		return parsed;
	}

	// Movie: cut at the first quality/source tag, keep a year if present.
	static const wchar_t* const tags[] = {
		L"2160p", L"1080p", L"720p", L"480p", L"4k", L"bluray", L"blu-ray",
		L"webrip", L"web-dl", L"webdl", L"hdtv", L"dvdrip", L"remastered",
		L"x264", L"x265", L"h264", L"h265", L"hevc"
	};
	CStringW lower = name;
	lower.MakeLower();
	int cut = -1;
	for (const auto* tag : tags) {
		const int pos = lower.Find(tag);
		if (pos > 0 && (cut < 0 || pos < cut)) {
			cut = pos;
		}
	}
	CStringW title = CleanTitle(cut > 0 ? name.Left(cut) : name);

	// Extract a trailing/embedded year (19xx/20xx) as a separate field.
	for (int i = 0; i + 3 < title.GetLength(); i++) {
		if (iswdigit(title[i]) && iswdigit(title[i + 1]) && iswdigit(title[i + 2]) && iswdigit(title[i + 3])) {
			const int year = _wtoi(title.Mid(i, 4));
			if (year >= 1900 && year <= 2099) {
				parsed.year = year;
				title = CleanTitle(title.Left(i) + L" " + title.Mid(i + 4));
				break;
			}
		}
	}
	parsed.titleOnly = title;
	parsed.query = title;
	if (parsed.year > 0) {
		parsed.query.AppendFormat(L" %d", parsed.year);
	}
	return parsed;
}

OnlineSubtitleParsedName ParseVideoFileName(const CStringW& videoPath)
{
	CStringW name = GetFileName(videoPath);
	const int dot = name.ReverseFind(L'.');
	if (dot > 0) {
		name.Truncate(dot);
	}
	return ParseNameText(name);
}

CStringW SanitizeFileName(CStringW name)
{
	const CStringW invalid = L"<>:\"/\\|?*";
	for (int i = 0; i < name.GetLength(); i++) {
		if (name[i] < 0x20 || invalid.Find(name[i]) >= 0) {
			name.SetAt(i, L'_');
		}
	}
	name.Trim();
	while (!name.IsEmpty() && (name[name.GetLength() - 1] == L'.' || name[name.GetLength() - 1] == L' ')) {
		name.Truncate(name.GetLength() - 1);
	}
	return name.IsEmpty() ? CStringW(L"subtitle") : name;
}

// UI strings pre-loaded on the UI thread (MFC resource handles are
// per-thread, so worker threads must not call ResStr themselves).
struct OnlineSubStrings {
	CStringW network;
	CStringW apiErrorFmt;
	CStringW noFiles;
	CStringW archiveOnly;
	CStringW downloadFailed;
	CStringW noAssrtToken;
	CStringW noSubdlKey;
	CStringW fullSeason;
	CStringW sourceFoundFmt;
	CStringW sourceNoResults;
	CStringW assrtTokenInvalid;
};

OnlineSubStrings LoadOnlineSubStrings()
{
	OnlineSubStrings s;
	s.network = ResStr(IDS_ONLINESUB_ERR_NETWORK);
	s.apiErrorFmt = ResStr(IDS_ONLINESUB_ERR_API);
	s.noFiles = ResStr(IDS_ONLINESUB_ERR_NO_FILES);
	s.archiveOnly = ResStr(IDS_ONLINESUB_ERR_ARCHIVE_ONLY);
	s.downloadFailed = ResStr(IDS_ONLINESUB_ERR_DOWNLOAD);
	s.noAssrtToken = ResStr(IDS_ONLINESUB_ERR_NO_ASSRT_TOKEN);
	s.noSubdlKey = ResStr(IDS_ONLINESUB_ERR_NO_SUBDL_KEY);
	s.fullSeason = ResStr(IDS_ONLINESUB_FULL_SEASON);
	s.sourceFoundFmt = ResStr(IDS_ONLINESUB_SOURCE_FOUND);
	s.sourceNoResults = ResStr(IDS_ONLINESUB_SOURCE_NO_RESULTS);
	s.assrtTokenInvalid = ResStr(IDS_ONLINESUB_ERR_ASSRT_TOKEN_INVALID);
	return s;
}

struct SearchRequest {
	int generation = 0;
	int source = 0; // 0 = Assrt, 1 = SubDL, 2 = both
	CStringW query;
	OnlineSubtitleParsedName parsed;
	CStringW assrtToken;
	CStringW subdlApiKey;
	OnlineSubStrings strings;
};

struct SearchResult {
	int generation = 0;
	std::vector<OnlineSubtitleItem> items;
	// Per-source outcome, e.g. "Assrt: 12 | SubDL: <error>", so one
	// source failing never hides what the other source returned.
	CStringW summary;
};

struct DownloadRequest {
	int generation = 0;
	OnlineSubtitleItem item;
	OnlineSubtitleParsedName parsed;
	CStringW videoPath;
	CStringW assrtToken;
	OnlineSubStrings strings;
};

struct DownloadResult {
	int generation = 0;
	std::vector<CStringW> files;
	CStringW error;
	bool savedBesideVideo = false;
};

// ---------------- Assrt ----------------

bool AssrtApiGet(const CStringW& token, const CStringW& path, const CStringW& extraQuery,
				 const OnlineSubStrings& strings, rapidjson::Document& json, CStringW& error)
{
	// api.assrt.net answers normally (nginx, chunked JSON), but on
	// some machines WinInet fails to parse its response and reports
	// ERROR_HTTP_INVALID_SERVER_RESPONSE (12152) over both https and
	// http, possibly involving the system proxy. So try several
	// channels in order (see below), https before http, and stop at the
	// first channel that returns parseable JSON. API-level errors
	// (HTTP 400 + JSON body, e.g. invalid token) are definitive and
	// handled below, not retried over other channels.
	// The user runs a TUN-mode proxy: traffic is captured at the
	// network adapter, so app-level "direct" still goes through the
	// proxy and PRECONFIG/DIRECT differ little. WinHTTP direct goes
	// first (no WPAD/system-proxy probing; TUN captures it anyway),
	// then WinInet, then WinHTTP automatic proxy, then WinInet
	// direct. The first channel is retried once at the end of the
	// https round: TUN rule routing can fail intermittently, and a
	// retry may land on a working route.
	struct Attempt { ApiChannel channel; bool retry; };
	static const Attempt httpsAttempts[] = {
		{ ApiChannel::WinHttpDirect, false },
		{ ApiChannel::WinInetPreconfig, false },
		{ ApiChannel::WinHttpAutoProxy, false },
		{ ApiChannel::WinInetDirect, false },
		{ ApiChannel::WinHttpDirect, true },
	};
	static const Attempt httpAttempts[] = {
		{ ApiChannel::WinHttpDirect, false },
		{ ApiChannel::WinInetPreconfig, false },
		{ ApiChannel::WinHttpAutoProxy, false },
		{ ApiChannel::WinInetDirect, false },
	};
	std::vector<CStringW> failures;
	bool gotJson = false;
	for (int scheme = 0; scheme < 2 && !gotJson; scheme++) {
		const wchar_t* schemeName = scheme == 0 ? L"https" : L"http";
		CStringW url;
		url.Format(L"%s://api.assrt.net/v1%s?token=%s%s",
				   schemeName, path.GetString(),
				   PercentEncode(token).GetString(), extraQuery.GetString());
		const Attempt* attempts = scheme == 0 ? httpsAttempts : httpAttempts;
		const size_t attemptCount = scheme == 0 ? _countof(httpsAttempts) : _countof(httpAttempts);
		for (size_t i = 0; i < attemptCount; i++) {
			if (attempts[i].retry) {
				::Sleep(800);
			}
			HttpDiag diag;
			gotJson = HttpApiGetJsonChannel(url, attempts[i].channel, json, diag, true);
			if (gotJson) {
				break;
			}
			diag.channel.Format(L"%s/%s%s", schemeName,
								ChannelLabel(attempts[i].channel),
								attempts[i].retry ? L"#2" : L"");
			failures.push_back(diag.Describe());
		}
	}
	if (!gotJson) {
		CStringW detail;
		for (size_t i = 0; i < failures.size(); i++) {
			if (i > 0) {
				detail += L"; ";
			}
			detail += failures[i];
		}
		error.Format(L"Assrt: %s [%s]", strings.network.GetString(), detail.GetString());
		return false;
	}
	int status = -1;
	getJsonValue(json, "status", status);
	if (status != 0) {
		CStringW errmsg = JsonStr(json, "errmsg");
		CStringW errmsgLower = errmsg;
		errmsgLower.MakeLower();
		if (status == 20001 || errmsgLower.Find(L"invalid token") >= 0) {
			error = strings.assrtTokenInvalid;
			return false;
		}
		if (errmsg.IsEmpty()) {
			errmsg.Format(L"%d", status);
		}
		error.Format(strings.apiErrorFmt, L"Assrt", errmsg.GetString());
		return false;
	}
	return true;
}

bool SearchAssrt(const SearchRequest& req, std::vector<OnlineSubtitleItem>& items, CStringW& error)
{
	auto doSearch = [&](const CStringW& q, std::vector<OnlineSubtitleItem>& out) -> bool {
		CStringW extra;
		extra.Format(L"&q=%s&cnt=%d&pos=0", PercentEncode(q).GetString(), MAX_RESULTS);
		rapidjson::Document json;
		if (!AssrtApiGet(req.assrtToken, L"/sub/search", extra, req.strings, json, error)) {
			return false;
		}
		const rapidjson::Value* sub = GetJsonObject(json, "sub");
		if (!sub) {
			return true;
		}
		for (const rapidjson::Value* s : JsonArrayOrSingle(*sub, "subs")) {
			OnlineSubtitleItem item;
			item.source = L"Assrt";
			const int id = JsonInt(*s, "id", 0);
			if (id > 0) {
				item.id.Format(L"%d", id);
			}
			item.title = JsonStr(*s, "native_name");
			if (item.title.IsEmpty()) {
				item.title = JsonStr(*s, "videoname");
			}
			if (item.title.IsEmpty()) {
				item.title = item.id;
			}
			if (const rapidjson::Value* lang = GetJsonObject(*s, "lang")) {
				item.language = JsonStr(*lang, "desc");
			}
			item.format = JsonStr(*s, "subtype");
			CStringW site = JsonStr(*s, "release_site");
			CStringW uploaded = JsonStr(*s, "upload_time");
			item.info = site;
			if (!uploaded.IsEmpty()) {
				if (!item.info.IsEmpty()) {
					item.info += L"  ";
				}
				item.info += uploaded;
			}
			if (!item.id.IsEmpty()) {
				out.push_back(item);
			}
		}
		return true;
	};

	if (!doSearch(req.query, items)) {
		return false;
	}
	// A "Title SxxEyy" query can miss season-pack uploads; fall back to
	// the title only (same behaviour as the IINA Assrt plugin).
	if (items.empty() && !req.parsed.titleOnly.IsEmpty() && req.parsed.titleOnly != req.query) {
		return doSearch(req.parsed.titleOnly, items);
	}
	return true;
}

// Assrt serves files from fileN.assrt.net, whose DNS does not resolve
// everywhere. The same server behind api.assrt.net serves the files as
// long as the Host header carries the original file host.
void RewriteAssrtFileUrl(CStringW& url, CStringW& headers)
{
	const int schemeEnd = url.Find(L"://");
	if (schemeEnd < 0) {
		return;
	}
	const int hostStart = schemeEnd + 3;
	const int pathStart = url.Find(L'/', hostStart);
	if (pathStart < 0) {
		return;
	}
	const CStringW host = url.Mid(hostStart, pathStart - hostStart);
	CStringW hostLower = host;
	hostLower.MakeLower();
	if (hostLower.Find(L"assrt.net") < 0 || hostLower.Left(4) != L"file") {
		return;
	}
	const CStringW path = EncodeUrlPathIfNeeded(url.Mid(pathStart));
	url = L"http://api.assrt.net" + path;
	headers.Format(L"Host: %s\r\n", host.GetString());
}

bool ResolveAssrtFiles(const DownloadRequest& req, std::vector<OnlineSubtitleItem::File>& files, CStringW& error)
{
	CStringW extra;
	extra.Format(L"&id=%s", PercentEncode(req.item.id).GetString());
	rapidjson::Document json;
	if (!AssrtApiGet(req.assrtToken, L"/sub/detail", extra, req.strings, json, error)) {
		return false;
	}
	const rapidjson::Value* sub = GetJsonObject(json, "sub");
	if (!sub) {
		error = req.strings.noFiles;
		return false;
	}
	const auto subs = JsonArrayOrSingle(*sub, "subs");
	if (subs.empty()) {
		error = req.strings.noFiles;
		return false;
	}
	const rapidjson::Value& detail = *subs[0];
	for (const rapidjson::Value* f : JsonArrayOrSingle(detail, "filelist")) {
		OnlineSubtitleItem::File file;
		file.name = JsonStr(*f, "f");
		file.url = JsonStr(*f, "url");
		if (!file.url.IsEmpty() && IsSubtitleFileName(file.name)) {
			RewriteAssrtFileUrl(file.url, file.headers);
			files.push_back(file);
		}
	}
	if (files.empty()) {
		const CStringW url = JsonStr(detail, "url");
		const CStringW filename = JsonStr(detail, "filename");
		if (!url.IsEmpty() && IsSubtitleFileName(filename)) {
			OnlineSubtitleItem::File file;
			file.name = filename;
			file.url = url;
			RewriteAssrtFileUrl(file.url, file.headers);
			files.push_back(file);
		}
	}
	if (files.empty()) {
		// Old uploads are often rar bundles with no extracted file list.
		error = req.strings.archiveOnly;
		return false;
	}
	return true;
}

// ---------------- SubDL ----------------

bool SearchSubDL(const SearchRequest& req, std::vector<OnlineSubtitleItem>& items, CStringW& error)
{
	const CStringW query = req.parsed.titleOnly.IsEmpty() ? req.query : req.parsed.titleOnly;

	// One API attempt. With filters, type/season/episode/year are sent;
	// without, only the plain title (downgrade retry, see below).
	auto attempt = [&](bool withFilters, std::vector<OnlineSubtitleItem>& out,
					   CStringW& attemptError, CStringW& rawError) -> bool {
		CStringW url;
		url.Format(L"https://api.subdl.com/api/v1/subtitles?api_key=%s&film_name=%s"
				   L"&languages=ZH-HANS,ZH-HANT,EN&subs_per_page=%d&unpack=1&releases=1&client=custom_integration",
				   PercentEncode(req.subdlApiKey).GetString(), PercentEncode(query).GetString(), MAX_RESULTS);
		if (withFilters) {
			if (req.parsed.season >= 0 && req.parsed.episode >= 0) {
				url.AppendFormat(L"&type=tv&season_number=%d&episode_number=%d", req.parsed.season, req.parsed.episode);
			} else {
				url += L"&type=movie";
				if (req.parsed.year > 0) {
					url.AppendFormat(L"&year=%d", req.parsed.year);
				}
			}
		}

		rapidjson::Document json;
		HttpDiag diag;
		if (!HttpApiGetJson(url, json, diag)) {
			attemptError.Format(L"SubDL: %s [%s]", req.strings.network.GetString(),
								diag.Describe().GetString());
			return false;
		}
		bool status = false;
		getJsonValue(json, "status", status);
		if (!status) {
			rawError = JsonStr(json, "error");
			if (rawError.IsEmpty()) {
				rawError = L"unknown";
			}
			attemptError.Format(req.strings.apiErrorFmt, L"SubDL", rawError.GetString());
			if (diag.httpStatus != 0 && diag.httpStatus != 200) {
				attemptError.AppendFormat(L" [%s]", diag.Describe().GetString());
			}
			return false;
		}

		for (const rapidjson::Value* s : JsonArrayOrSingle(json, "subtitles")) {
			OnlineSubtitleItem item;
			item.source = L"SubDL";
			item.title = JsonStr(*s, "release_name");
			if (item.title.IsEmpty()) {
				item.title = JsonStr(*s, "name");
			}
			item.language = JsonStr(*s, "language");
			if (item.language.IsEmpty()) {
				item.language = JsonStr(*s, "lang");
			}
			CStringW info;
			const int fps = JsonInt(*s, "fps", 0);
			if (fps > 0) {
				info.AppendFormat(L"%dfps", fps);
			}
			bool hi = false, fullSeason = false;
			getJsonValue(*s, "hi", hi);
			getJsonValue(*s, "full_season", fullSeason);
			if (hi) {
				if (!info.IsEmpty()) info += L"  ";
				info += L"HI";
			}
			if (fullSeason) {
				if (!info.IsEmpty()) info += L"  ";
				info += req.strings.fullSeason;
			}
			item.info = info;

			for (const rapidjson::Value* f : JsonArrayOrSingle(*s, "unpack_files")) {
				OnlineSubtitleItem::File file;
				file.name = JsonStr(*f, "name");
				CStringW format = JsonStr(*f, "format");
				format.MakeLower();
				const CStringW fileUrl = JsonStr(*f, "url");
				if (fileUrl.IsEmpty() || file.name.IsEmpty()) {
					continue;
				}
				if (!format.IsEmpty() && !IsSubtitleFileName(L"x." + format)) {
					continue;
				}
				if (!IsSubtitleFileName(file.name)) {
					continue;
				}
				file.url = (fileUrl.Left(4) == L"http") ? fileUrl : (L"https://dl.subdl.com" + fileUrl);
				file.season = JsonInt(*f, "season", -1);
				file.episode = JsonInt(*f, "episode", -1);
				item.files.push_back(file);
				if (item.format.IsEmpty()) {
					item.format = format.IsEmpty() ? FileExtLower(file.name) : format;
				}
			}
			// Results without unpack_files are zip bundles; v1 cannot use them.
			if (!item.files.empty()) {
				if (item.title.IsEmpty()) {
					item.title = item.files[0].name;
				}
				out.push_back(item);
			}
		}
		return true;
	};

	CStringW rawError;
	if (attempt(true, items, error, rawError)) {
		return true;
	}
	// SubDL could not match the title with type/season/episode/year
	// filters (parse mismatch or its data differs): retry once with
	// only the plain title before giving up.
	CStringW rawLower = rawError;
	rawLower.MakeLower();
	if (rawLower.Find(L"can't find") >= 0 || rawLower.Find(L"cannot find") >= 0
			|| rawLower.Find(L"not found") >= 0) {
		std::vector<OnlineSubtitleItem> retryItems;
		CStringW retryError, retryRaw;
		if (attempt(false, retryItems, retryError, retryRaw)) {
			items = retryItems;
			error.Empty();
			return true;
		}
		error = retryError;
	}
	return false;
}

// ---------------- download to disk ----------------

CStringW LanguageSuffix(const OnlineSubtitleItem& item)
{
	CStringW lang = item.language;
	lang.MakeLower();
	if (lang.Find(L"zh-hans") >= 0 || lang.Find(L"chs") >= 0 || lang.Find(L"简") >= 0) {
		return L"chs";
	}
	if (lang.Find(L"zh-hant") >= 0 || lang.Find(L"cht") >= 0 || lang.Find(L"繁") >= 0) {
		return L"cht";
	}
	if (lang.Find(L"zh") >= 0 || lang.Find(L"chi") >= 0 || lang.Find(L"中") >= 0) {
		return L"chi";
	}
	if (lang.Find(L"en") >= 0 || lang.Find(L"英") >= 0) {
		return L"eng";
	}
	return item.source == L"Assrt" ? CStringW(L"chi") : CStringW(L"sub");
}

bool WriteFileBytes(const CStringW& path, const std::vector<BYTE>& data)
{
	CFile file;
	if (!file.Open(path, CFile::modeCreate | CFile::modeWrite | CFile::typeBinary | CFile::shareDenyWrite)) {
		return false;
	}
	try {
		file.Write(data.data(), static_cast<UINT>(data.size()));
		file.Close();
	} catch (CException* e) {
		e->Delete();
		return false;
	}
	return true;
}

DownloadResult DoDownload(const DownloadRequest& req)
{
	DownloadResult result;
	result.generation = req.generation;

	std::vector<OnlineSubtitleItem::File> files = req.item.files;
	if (files.empty()) {
		if (req.item.source == L"Assrt") {
			if (!ResolveAssrtFiles(req, files, result.error)) {
				return result;
			}
		} else {
			result.error = req.strings.archiveOnly;
			return result;
		}
	}

	// For season packs keep only the playing episode when identifiable.
	if (req.parsed.episode >= 0 && files.size() > 1) {
		std::vector<OnlineSubtitleItem::File> matched;
		for (const auto& f : files) {
			if ((f.season == req.parsed.season && f.episode == req.parsed.episode)
					|| MatchesEpisode(f.name, req.parsed.season, req.parsed.episode)) {
				matched.push_back(f);
			}
		}
		if (!matched.empty()) {
			files = matched;
		}
	}
	if (files.size() > MAX_FILES_PER_ITEM) {
		files.resize(MAX_FILES_PER_ITEM);
	}

	const CStringW videoDir = GetFolderPath(req.videoPath);
	CStringW videoBase = GetFileName(req.videoPath);
	const int dot = videoBase.ReverseFind(L'.');
	if (dot > 0) {
		videoBase.Truncate(dot);
	}
	const bool canSaveBeside = !videoDir.IsEmpty() && req.videoPath.Find(L"://") < 0;

	for (size_t i = 0; i < files.size(); i++) {
		const auto& f = files[i];
		std::vector<BYTE> data;
		if (!HttpGet(f.url, f.headers, data, MAX_SUBTITLE_FILE)) {
			continue;
		}
		const CStringW ext = FileExtLower(f.name);
		CStringW dest;
		bool beside = false;
		if (canSaveBeside) {
			CStringW base;
			if (files.size() == 1) {
				base.Format(L"%s.%s.%s", videoBase.GetString(),
							LanguageSuffix(req.item).GetString(), ext.GetString());
			} else {
				base.Format(L"%s.%s.%zu.%s", videoBase.GetString(),
							LanguageSuffix(req.item).GetString(), i + 1, ext.GetString());
			}
			dest = videoDir + L"\\" + SanitizeFileName(base);
			// avoid overwriting an existing different file
			CStringW candidate = dest;
			for (int n = 2; ::PathFileExistsW(candidate); n++) {
				CStringW stem = dest.Left(dest.GetLength() - ext.GetLength() - 1);
				candidate.Format(L"%s (%d).%s", stem.GetString(), n, ext.GetString());
			}
			dest = candidate;
			beside = WriteFileBytes(dest, data);
		}
		if (!beside) {
			CStringW tempPath;
			if (GetTemporaryFilePath(L"." + ext, tempPath) && WriteFileBytes(tempPath, data)) {
				dest = tempPath;
			} else {
				continue;
			}
		} else {
			result.savedBesideVideo = true;
		}
		result.files.push_back(dest);
	}

	if (result.files.empty()) {
		result.error = req.strings.downloadFailed;
	}
	return result;
}

SearchResult DoSearch(const SearchRequest& req)
{
	SearchResult result;
	result.generation = req.generation;

	const bool wantAssrt = (req.source == 0 || req.source == 2);
	const bool wantSubDL = (req.source == 1 || req.source == 2);
	std::vector<CStringW> segments;

	auto addSegment = [&](const CStringW& source, bool ok, size_t count, const CStringW& error) {
		CStringW segment;
		if (!ok) {
			// API errors already carry the source name; others get it here.
			segment = (error.Find(source) == 0) ? error : (source + L": " + error);
		} else if (count > 0) {
			segment.Format(req.strings.sourceFoundFmt, source.GetString(), static_cast<int>(count));
		} else {
			segment.Format(req.strings.sourceNoResults, source.GetString());
		}
		segments.push_back(segment);
	};

	if (wantAssrt) {
		if (req.assrtToken.IsEmpty()) {
			addSegment(L"Assrt", false, 0, req.strings.noAssrtToken);
		} else {
			CStringW error;
			std::vector<OnlineSubtitleItem> items;
			const bool ok = SearchAssrt(req, items, error);
			addSegment(L"Assrt", ok, items.size(), error);
			if (ok) {
				result.items.insert(result.items.end(), items.begin(), items.end());
			}
		}
	}
	if (wantSubDL) {
		if (req.subdlApiKey.IsEmpty()) {
			addSegment(L"SubDL", false, 0, req.strings.noSubdlKey);
		} else {
			CStringW error;
			std::vector<OnlineSubtitleItem> items;
			const bool ok = SearchSubDL(req, items, error);
			addSegment(L"SubDL", ok, items.size(), error);
			if (ok) {
				result.items.insert(result.items.end(), items.begin(), items.end());
			}
		}
	}

	for (size_t i = 0; i < segments.size(); i++) {
		if (i > 0) {
			result.summary += L"  |  ";
		}
		result.summary += segments[i];
	}
	return result;
}

} // namespace

// COnlineSubtitlesDlg dialog

IMPLEMENT_DYNAMIC(COnlineSubtitlesDlg, CDialog)

COnlineSubtitlesDlg::COnlineSubtitlesDlg(const CStringW& videoPath, CWnd* pParent /*=nullptr*/)
	: CDialog(COnlineSubtitlesDlg::IDD, pParent)
	, m_videoPath(videoPath)
	, m_parsed(ParseVideoFileName(videoPath))
	, m_shared(std::make_shared<SharedState>())
{
}

COnlineSubtitlesDlg::~COnlineSubtitlesDlg()
{
	std::lock_guard<std::mutex> lock(m_shared->mutex);
	m_shared->alive = false;
	m_shared->hwnd = nullptr;
}

void COnlineSubtitlesDlg::DoDataExchange(CDataExchange* pDX)
{
	CDialog::DoDataExchange(pDX);
	DDX_Control(pDX, IDC_EDIT1, m_editQuery);
	DDX_Control(pDX, IDC_COMBO1, m_cbSource);
	DDX_Control(pDX, IDC_LIST1, m_list);
	DDX_Control(pDX, IDC_STATIC1, m_status);
}

BOOL COnlineSubtitlesDlg::OnInitDialog()
{
	CDialog::OnInitDialog();

	{
		std::lock_guard<std::mutex> lock(m_shared->mutex);
		m_shared->hwnd = m_hWnd;
		m_shared->alive = true;
	}

	m_cbSource.AddString(L"Assrt");
	m_cbSource.AddString(L"SubDL");
	m_cbSource.AddString(ResStr(IDS_ONLINESUB_BOTH_SOURCES));
	int source = AfxGetAppSettings().iOnlineSubtitleSource;
	if (source < 0 || source > 2) {
		source = 2;
	}
	m_cbSource.SetCurSel(source);

	m_editQuery.SetWindowTextW(m_parsed.query);

	m_list.SetExtendedStyle(LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER);
	m_list.InsertColumn(0, ResStr(IDS_ONLINESUB_COL_SOURCE), LVCFMT_LEFT, 55);
	m_list.InsertColumn(1, ResStr(IDS_ONLINESUB_COL_TITLE), LVCFMT_LEFT, 320);
	m_list.InsertColumn(2, ResStr(IDS_ONLINESUB_COL_LANGUAGE), LVCFMT_LEFT, 110);
	m_list.InsertColumn(3, ResStr(IDS_ONLINESUB_COL_FORMAT), LVCFMT_LEFT, 60);
	m_list.InsertColumn(4, ResStr(IDS_ONLINESUB_COL_INFO), LVCFMT_LEFT, 150);

	SetBusy(false, ResStr(IDS_ONLINESUB_HINT));
	DarkTheme::ThemeDialog(GetSafeHwnd());

	// Start searching right away when we have a query.
	if (!m_parsed.query.IsEmpty()) {
		StartSearch();
	}
	return TRUE;
}

BEGIN_MESSAGE_MAP(COnlineSubtitlesDlg, CDialog)
	ON_BN_CLICKED(IDC_BUTTON1, OnBnClickedSearch)
	ON_BN_CLICKED(IDC_BUTTON2, OnBnClickedDownload)
	ON_NOTIFY(NM_DBLCLK, IDC_LIST1, OnNMDblclkList)
	ON_MESSAGE(WM_ONLINESUB_SEARCH_DONE, OnSearchDone)
	ON_MESSAGE(WM_ONLINESUB_DOWNLOAD_DONE, OnDownloadDone)
END_MESSAGE_MAP()

void COnlineSubtitlesDlg::SetBusy(bool busy, const CStringW& status /*= CStringW()*/)
{
	m_busy = busy;
	if (m_hWnd) {
		GetDlgItem(IDC_BUTTON1)->EnableWindow(!busy);
		GetDlgItem(IDC_BUTTON2)->EnableWindow(!busy && m_list.GetSelectedCount() > 0);
		m_editQuery.EnableWindow(!busy);
		m_cbSource.EnableWindow(!busy);
		if (!status.IsEmpty()) {
			m_status.SetWindowTextW(status);
		}
	}
}

void COnlineSubtitlesDlg::PopulateList()
{
	m_list.DeleteAllItems();
	for (size_t i = 0; i < m_items.size(); i++) {
		const auto& item = m_items[i];
		const int row = m_list.InsertItem(static_cast<int>(i), item.source);
		m_list.SetItemText(row, 1, item.title);
		m_list.SetItemText(row, 2, item.language);
		m_list.SetItemText(row, 3, item.format);
		m_list.SetItemText(row, 4, item.info);
	}
	if (!m_items.empty()) {
		m_list.SetItemState(0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
	}
}

void COnlineSubtitlesDlg::StartSearch()
{
	if (m_busy) {
		return;
	}
	CStringW query;
	m_editQuery.GetWindowTextW(query);
	query.Trim();
	if (query.IsEmpty()) {
		m_status.SetWindowTextW(ResStr(IDS_ONLINESUB_ERR_NO_QUERY));
		return;
	}

	// Re-parse whatever is in the box (the user may have typed or
	// pasted a "1x04"-style name), and show the normalized query.
	m_parsed = ParseNameText(query);
	if (!m_parsed.query.IsEmpty() && m_parsed.query != query) {
		m_editQuery.SetWindowTextW(m_parsed.query);
	}

	SearchRequest req;
	req.generation = ++m_generation;
	req.source = m_cbSource.GetCurSel();
	req.query = m_parsed.query.IsEmpty() ? query : m_parsed.query;
	req.parsed = m_parsed;
	const CAppSettings& s = AfxGetAppSettings();
	req.assrtToken = Trimmed(s.strAssrtToken);
	req.subdlApiKey = Trimmed(s.strSubdlApiKey);
	req.strings = LoadOnlineSubStrings();
	AfxGetAppSettings().iOnlineSubtitleSource = req.source;

	m_items.clear();
	PopulateList();
	SetBusy(true, ResStr(IDS_ONLINESUB_SEARCHING));

	auto shared = m_shared;
	std::thread([shared, req]() {
		SearchResult* result = new SearchResult(DoSearch(req));
		std::lock_guard<std::mutex> lock(shared->mutex);
		if (!shared->alive || !shared->hwnd
				|| !::PostMessageW(shared->hwnd, WM_ONLINESUB_SEARCH_DONE, 0, reinterpret_cast<LPARAM>(result))) {
			delete result;
		}
	}).detach();
}

LRESULT COnlineSubtitlesDlg::OnSearchDone(WPARAM /*wParam*/, LPARAM lParam)
{
	std::unique_ptr<SearchResult> result(reinterpret_cast<SearchResult*>(lParam));
	if (!result || result->generation != m_generation) {
		return 0;
	}
	m_items = std::move(result->items);
	PopulateList();
	CStringW status = result->summary;
	if (!m_items.empty()) {
		CStringW found;
		found.Format(ResStr(IDS_ONLINESUB_FOUND), static_cast<int>(m_items.size()));
		status += L"  " + found;
	} else if (status.IsEmpty()) {
		status = ResStr(IDS_ONLINESUB_NO_RESULTS);
	}
	SetBusy(false, status);
	return 0;
}

void COnlineSubtitlesDlg::StartDownload(int index)
{
	if (m_busy || index < 0 || index >= static_cast<int>(m_items.size())) {
		return;
	}
	DownloadRequest req;
	req.generation = ++m_generation;
	req.item = m_items[index];
	req.parsed = m_parsed;
	req.videoPath = m_videoPath;
	req.assrtToken = Trimmed(AfxGetAppSettings().strAssrtToken);
	req.strings = LoadOnlineSubStrings();

	SetBusy(true, ResStr(IDS_ONLINESUB_DOWNLOADING));

	auto shared = m_shared;
	std::thread([shared, req]() {
		DownloadResult* result = new DownloadResult(DoDownload(req));
		std::lock_guard<std::mutex> lock(shared->mutex);
		if (!shared->alive || !shared->hwnd
				|| !::PostMessageW(shared->hwnd, WM_ONLINESUB_DOWNLOAD_DONE, 0, reinterpret_cast<LPARAM>(result))) {
			delete result;
		}
	}).detach();
}

LRESULT COnlineSubtitlesDlg::OnDownloadDone(WPARAM /*wParam*/, LPARAM lParam)
{
	std::unique_ptr<DownloadResult> result(reinterpret_cast<DownloadResult*>(lParam));
	if (!result || result->generation != m_generation) {
		return 0;
	}
	if (result->files.empty()) {
		SetBusy(false, result->error.IsEmpty() ? ResStr(IDS_ONLINESUB_ERR_DOWNLOAD) : result->error);
		return 0;
	}
	m_downloadedFiles = std::move(result->files);
	EndDialog(IDOK);
	return 0;
}

void COnlineSubtitlesDlg::OnBnClickedSearch()
{
	StartSearch();
}

void COnlineSubtitlesDlg::OnBnClickedDownload()
{
	StartDownload(m_list.GetNextItem(-1, LVNI_SELECTED));
}

void COnlineSubtitlesDlg::OnNMDblclkList(NMHDR* /*pNMHDR*/, LRESULT* pResult)
{
	*pResult = 0;
	StartDownload(m_list.GetNextItem(-1, LVNI_SELECTED));
}

void COnlineSubtitlesDlg::OnOK()
{
	// Enter in the query box searches; Enter elsewhere downloads.
	if (GetFocus() == &m_editQuery) {
		StartSearch();
		return;
	}
	const int index = m_list.GetNextItem(-1, LVNI_SELECTED);
	if (index >= 0) {
		StartDownload(index);
	}
}

void COnlineSubtitlesDlg::OnCancel()
{
	// Workers hold only the shared state; closing now is safe.
	{
		std::lock_guard<std::mutex> lock(m_shared->mutex);
		m_shared->alive = false;
		m_shared->hwnd = nullptr;
	}
	CDialog::OnCancel();
}

BOOL COnlineSubtitlesDlg::PreTranslateMessage(MSG* pMsg)
{
	if (pMsg->message == WM_KEYDOWN && pMsg->wParam == VK_RETURN && GetFocus() == &m_editQuery) {
		StartSearch();
		return TRUE;
	}
	return CDialog::PreTranslateMessage(pMsg);
}
