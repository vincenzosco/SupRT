//
// SelfTest.cpp
//

#include "pch.h"
#include "Services\SelfTest.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <exception>
#include <thread>
#include <vector>

#include <wrl\client.h>
#include <wrl\wrappers\corewrappers.h>

#include "sqlite3.h"
#include "Data\utf.h"
#include "Platform\AppContainer.h"
#include "Platform\Proximity.h"
#include "Services\CallAudio.h"
#include "Services\LiveTile.h"
#include "sup_core.h"

using Sup::Services::CallAudio;

using namespace concurrency;
using namespace Microsoft::WRL;
using namespace Microsoft::WRL::Wrappers;
using namespace Windows::Networking;
using namespace Windows::Networking::Connectivity;

namespace
{
	// Windows.Phone.Networking.Voip, after the 8.0 kit's
	// windows.phone.networking.voip.idl: the phone has the class (Silverlight's
	// VoIP apps, WhatsApp's call screen), the 8.1 SDK's metadata does not. Only
	// the slots up to what the check calls; the enum is an int, the TimeSpan and
	// the EventRegistrationTokens INT64s (never called).
	MIDL_INTERFACE("10FB55BB-E07D-407E-BC39-F7CC3641D979")
	IVoipCallCoordinatorStatics : public IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE GetDefault(IInspectable **coordinator) = 0;
	};

	MIDL_INTERFACE("0D5F3579-F6DD-4E10-9F25-3D8C91376EE8")
	IVoipCallCoordinator : public IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE add_MuteRequested(IUnknown *handler, INT64 *token) = 0;
		virtual HRESULT STDMETHODCALLTYPE remove_MuteRequested(INT64 token) = 0;
		virtual HRESULT STDMETHODCALLTYPE add_UnmuteRequested(IUnknown *handler, INT64 *token) = 0;
		virtual HRESULT STDMETHODCALLTYPE remove_UnmuteRequested(INT64 token) = 0;
		virtual HRESULT STDMETHODCALLTYPE RequestNewIncomingCall(HSTRING context, HSTRING contactName, HSTRING contactNumber,
			IUnknown *contactImage, HSTRING serviceName, IUnknown *brandingImage, HSTRING callDetails, IUnknown *ringtone,
			int media, INT64 ringTimeout, IInspectable **call) = 0;
		virtual HRESULT STDMETHODCALLTYPE RequestNewOutgoingCall(HSTRING context, HSTRING contactName, HSTRING serviceName,
			int media, IInspectable **call) = 0;
	};

	MIDL_INTERFACE("716654BE-28E8-495E-B657-8053074B4150")
	IVoipPhoneCall : public IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE add_EndRequested(IUnknown *handler, INT64 *token) = 0;
		virtual HRESULT STDMETHODCALLTYPE remove_EndRequested(INT64 token) = 0;
		virtual HRESULT STDMETHODCALLTYPE add_HoldRequested(IUnknown *handler, INT64 *token) = 0;
		virtual HRESULT STDMETHODCALLTYPE remove_HoldRequested(INT64 token) = 0;
		virtual HRESULT STDMETHODCALLTYPE add_ResumeRequested(IUnknown *handler, INT64 *token) = 0;
		virtual HRESULT STDMETHODCALLTYPE remove_ResumeRequested(INT64 token) = 0;
		virtual HRESULT STDMETHODCALLTYPE add_AnswerRequested(IUnknown *handler, INT64 *token) = 0;
		virtual HRESULT STDMETHODCALLTYPE remove_AnswerRequested(INT64 token) = 0;
		virtual HRESULT STDMETHODCALLTYPE add_RejectRequested(IUnknown *handler, INT64 *token) = 0;
		virtual HRESULT STDMETHODCALLTYPE remove_RejectRequested(INT64 token) = 0;
		virtual HRESULT STDMETHODCALLTYPE NotifyCallHeld() = 0;
		virtual HRESULT STDMETHODCALLTYPE NotifyCallActive() = 0;
		virtual HRESULT STDMETHODCALLTYPE NotifyCallEnded() = 0;
	};

	std::string Line(const char *name, bool ok, const std::string &detail)
	{
		return std::string(name) + (ok ? " ok " : " FAIL ") + detail + "\n";
	}

	// supd.blocked's state and the last lines of supd.log, from LocalState\sup.
	std::string CheckSupd()
	{
		const std::wstring dir = std::wstring(Windows::Storage::ApplicationData::Current->LocalFolder->Path->Data()) + L"\\sup\\";
		std::string out;
		WIN32_FILE_ATTRIBUTE_DATA blocked;
		if (GetFileAttributesExW((dir + L"supd.blocked").c_str(), GetFileExInfoStandard, &blocked))
		{
			SYSTEMTIME utc, t;
			FileTimeToSystemTime(&blocked.ftLastWriteTime, &utc);
			SystemTimeToTzSpecificLocalTime(nullptr, &utc, &t);
			char when[32];
			sprintf_s(when, "%02u-%02u %02u:%02u", t.wMonth, t.wDay, t.wHour, t.wMinute);
			out = Line("supd", false, std::string("off since ") + when + ": the phone went down while it started at boot. "
				"Settings: background off, then on, to try again");
		}
		else
		{
			out = Line("supd", true, "not blocked");
		}
		HANDLE h = CreateFile2((dir + L"logs\\supd.log").c_str(), GENERIC_READ,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, nullptr);
		if (h == INVALID_HANDLE_VALUE)
		{
			return out + Line("supd-log", false, "no supd.log");
		}
		// The last 2 KB are enough for its last lines.
		FILE_STANDARD_INFO info = {};
		GetFileInformationByHandleEx(h, FileStandardInfo, &info, sizeof info);
		LARGE_INTEGER from;
		from.QuadPart = info.EndOfFile.QuadPart > 2048 ? info.EndOfFile.QuadPart - 2048 : 0;
		SetFilePointerEx(h, from, nullptr, FILE_BEGIN);
		char buf[2048];
		DWORD got = 0;
		if (!ReadFile(h, buf, sizeof buf, &got, nullptr))
		{
			got = 0;
		}
		CloseHandle(h);
		std::string tail(buf, got);
		if (from.QuadPart > 0)
		{
			tail.erase(0, tail.find('\n') + 1);   // a cut line
		}
		std::vector<std::string> lines;
		size_t at = 0;
		while (at < tail.size())
		{
			size_t end = tail.find('\n', at);
			if (end == std::string::npos) end = tail.size();
			std::string line = tail.substr(at, end - at);
			if (!line.empty() && line.back() == '\r') line.pop_back();
			if (!line.empty()) lines.push_back(line);
			at = end + 1;
		}
		const size_t first = lines.size() > 8 ? lines.size() - 8 : 0;
		for (size_t i = first; i < lines.size(); ++i)
		{
			out += "supd-log " + lines[i] + "\n";
		}
		return out;
	}

	std::string CheckThread()
	{
		std::atomic<int> value(0);
		std::thread t([&value]() { value = 42; });
		t.join();
		return Line("app-thread", value == 42, value == 42 ? "joined" : "did not run");
	}

	std::string CheckSqlite()
	{
		return Line("sqlite", true, sqlite3_libversion());
	}

	std::string CheckAppContainer()
	{
		bool inContainer = false;
		unsigned long error = 0;
		if (!Sup::Native::QueryIsAppContainer(inContainer, error))
		{
			return Line("appcontainer", false, "error " + std::to_string(error));
		}
		return Line("appcontainer", true, inContainer ? "yes" : "no");
	}

	// Which of a call's capabilities the token has (voip plan V3: no camera
	// samples came on the Lumia 930 - was it a capability?). A capability's
	// SID is S-1-15-3-1024-<SHA-256 of its name in UTF-16LE>; the names are
	// WhatsApp 2.18's WMAppManifest ones a call touches, ours from
	// WindowsPhoneReservedAppInfo.xml, and guesses at what the appx's webcam
	// and microphone become. Hashed in Python:
	// hashlib.sha256(name.encode('utf-16-le')).
	struct KnownCap
	{
		const char *name;
		unsigned char hash[32];
	};
	const KnownCap kCallCaps[] = {
		{ "ID_CAP_VOIP", { 0x02, 0x21, 0x4D, 0x41, 0x5A, 0xB3, 0xA7, 0xC5, 0x9A, 0x0D, 0x89, 0x78, 0xAB, 0xA7, 0xDF, 0x7D, 0x42, 0x29, 0xB0, 0xED, 0xD5, 0xA0, 0xBE, 0x66, 0xBE, 0x24, 0x27, 0x40, 0xD8, 0x18, 0xCE, 0xF7 } },
		{ "ID_CAP_BUILTIN_SHUTDOWN", { 0xA2, 0x99, 0xB2, 0x68, 0xAA, 0x89, 0xDF, 0x5B, 0x93, 0x1F, 0x82, 0x97, 0x54, 0x3C, 0x6B, 0x20, 0x5C, 0x28, 0xD6, 0x76, 0xF8, 0xC1, 0x3E, 0xE8, 0x04, 0xC5, 0xFA, 0x8D, 0x11, 0x7E, 0x92, 0x33 } },
		{ "ID_CAP_AUDIO_INTERNAL", { 0x8A, 0xBE, 0x78, 0xED, 0x80, 0x2C, 0x4D, 0x74, 0xD3, 0xF0, 0x9B, 0x11, 0x84, 0x8F, 0x18, 0xEA, 0xB2, 0x28, 0x2F, 0x7E, 0x83, 0x13, 0x28, 0x58, 0x41, 0x17, 0x7B, 0x18, 0x1D, 0xA7, 0xDB, 0xA5 } },
		{ "ID_CAP_ISV_CAMERA", { 0xBC, 0x55, 0x11, 0xD5, 0xD9, 0xDA, 0x70, 0x68, 0x3C, 0x25, 0xDA, 0x44, 0x5F, 0x85, 0xC2, 0x22, 0x89, 0xF6, 0x00, 0xBE, 0x58, 0x37, 0xB4, 0x77, 0x86, 0xC7, 0x5F, 0x96, 0x9B, 0x84, 0x8B, 0x73 } },
		{ "ID_CAP_MICROPHONE", { 0xC5, 0x49, 0x4F, 0x37, 0x25, 0x34, 0xCF, 0x00, 0x3E, 0x6D, 0x92, 0xC2, 0xB1, 0x69, 0xCA, 0x2A, 0xD2, 0x34, 0xB7, 0x43, 0xEC, 0xCE, 0x31, 0x5C, 0x0C, 0x10, 0xD3, 0x16, 0x9F, 0x1C, 0xF4, 0x84 } },
		{ "ID_CAP_NETWORKING", { 0x21, 0x8F, 0x43, 0x08, 0xD7, 0x93, 0xAB, 0x7D, 0x1B, 0x04, 0xFF, 0xCB, 0xCA, 0x4D, 0x0C, 0xA8, 0xF7, 0xFB, 0xB5, 0x8E, 0x50, 0x96, 0x78, 0x65, 0x0D, 0x7B, 0x9A, 0x9D, 0x47, 0x60, 0xEE, 0xB4 } },
		{ "ID_CAP_MEDIALIB_AUDIO", { 0xD7, 0x30, 0x08, 0x6D, 0x11, 0xA2, 0xDB, 0xAD, 0xFC, 0xAF, 0xCD, 0x64, 0xA0, 0xFD, 0xC3, 0x79, 0x15, 0x65, 0xC2, 0xB7, 0x59, 0x02, 0xE3, 0x99, 0x85, 0x78, 0x35, 0x9E, 0xED, 0x6C, 0xCE, 0x43 } },
		{ "ID_CAP_MEDIALIB_PHOTO", { 0x61, 0x51, 0xF3, 0xE0, 0x78, 0x7A, 0x37, 0xE8, 0x6E, 0x2D, 0xBD, 0xA4, 0xD2, 0x0D, 0x5A, 0x8D, 0xED, 0x20, 0x07, 0xB1, 0xCA, 0x13, 0xC7, 0xF4, 0x87, 0xB4, 0x0E, 0x42, 0x3C, 0x52, 0xCF, 0xCA } },
		{ "ID_CAP_MEDIALIB_PLAYBACK", { 0xE7, 0xAF, 0xBA, 0xB5, 0xD9, 0xE8, 0xD7, 0x0C, 0xAD, 0x0E, 0x6D, 0x17, 0xB7, 0xBA, 0x84, 0x7B, 0x40, 0x2B, 0xA2, 0x8D, 0xAD, 0x0B, 0x0D, 0x20, 0xA0, 0x20, 0xA7, 0x4B, 0x6D, 0xA7, 0x10, 0x17 } },
		{ "ID_CAP_SENSORS", { 0xD1, 0x14, 0x54, 0x35, 0xB9, 0xED, 0xD8, 0x6E, 0xC7, 0x85, 0x10, 0x38, 0xEA, 0x39, 0x40, 0x94, 0x92, 0x40, 0x63, 0x79, 0x1D, 0x0F, 0x38, 0xF1, 0x46, 0xE6, 0x3D, 0xBB, 0x1A, 0xA3, 0x5D, 0x6C } },
		{ "ID_CAP_PHONEDIALER", { 0x48, 0xA5, 0x26, 0x41, 0x7D, 0x10, 0x95, 0x55, 0x53, 0x0E, 0x0F, 0x41, 0x6B, 0xF0, 0xA6, 0xEF, 0xE2, 0x5A, 0x7E, 0x71, 0x37, 0xC2, 0x2E, 0xEB, 0x7C, 0x00, 0xAB, 0xFD, 0x02, 0x7E, 0x59, 0x7B } },
		{ "ID_CAP_CONTACTS", { 0x1C, 0x65, 0x5B, 0x47, 0xE2, 0x7F, 0x5B, 0x46, 0xBF, 0x79, 0x7A, 0x33, 0x9B, 0xBB, 0x6D, 0x59, 0xAD, 0xDB, 0xD8, 0x0F, 0xE5, 0x4F, 0x76, 0xC5, 0x04, 0xDB, 0x61, 0x12, 0x06, 0x70, 0x00, 0x34 } },
		{ "ID_CAP_IDENTITY_DEVICE", { 0x42, 0xE7, 0x64, 0xCC, 0x47, 0x01, 0xA6, 0x82, 0xC0, 0xD6, 0xBE, 0x0C, 0x18, 0x0B, 0x1E, 0x3B, 0x1D, 0x2E, 0xD3, 0x0B, 0x4D, 0x72, 0x3A, 0xED, 0xEF, 0xD3, 0x20, 0xF5, 0x81, 0xEE, 0x70, 0x93 } },
		{ "ID_CAP_WEBCAM", { 0x61, 0xAC, 0xC2, 0xDA, 0xAF, 0x97, 0xFD, 0xF0, 0xEF, 0x82, 0xB7, 0x43, 0xCC, 0x78, 0x59, 0x7B, 0x33, 0xA4, 0x69, 0x06, 0x22, 0xA1, 0x53, 0x9E, 0x1C, 0x97, 0xA4, 0x1E, 0xB5, 0xC8, 0xB1, 0x42 } },
		{ "ID_CAP_CAMERA", { 0xB8, 0xD9, 0x56, 0x3A, 0x12, 0xFD, 0x35, 0x07, 0x7F, 0x0D, 0x15, 0x16, 0x6A, 0xFC, 0x0A, 0xD7, 0xB7, 0x2D, 0xD5, 0xAC, 0x71, 0x9E, 0x95, 0x45, 0x87, 0xF8, 0x16, 0x7F, 0x55, 0xD7, 0x8A, 0xA4 } },
		{ "WEBCAM", { 0x81, 0x5C, 0x3D, 0xF6, 0xA2, 0x93, 0x47, 0xFE, 0xBD, 0xEF, 0x21, 0xEB, 0xF8, 0x0E, 0x15, 0xAA, 0xA1, 0xA5, 0x0C, 0xC9, 0xCA, 0x22, 0x8F, 0xF0, 0x3E, 0x84, 0x8A, 0x9E, 0x6E, 0xBB, 0x34, 0xD6 } },
		{ "MICROPHONE", { 0x32, 0xCA, 0x38, 0xEE, 0x32, 0xF3, 0x50, 0xD6, 0xEC, 0x8C, 0x6D, 0xCF, 0x95, 0xDF, 0xC2, 0xE8, 0xBB, 0xA0, 0xAD, 0x87, 0xB7, 0x8E, 0xE0, 0xB6, 0xD9, 0xF0, 0x19, 0xB3, 0x9A, 0xE4, 0x7D, 0xFD } },
	};

	std::string CheckCallCaps()
	{
		std::string has, lacks;
		unsigned long count = 0;
		for (size_t i = 0; i < sizeof kCallCaps / sizeof kCallCaps[0]; ++i)
		{
			unsigned char sid[48] = { 0x01, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0F, 0x03, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00 };
			memcpy(sid + 16, kCallCaps[i].hash, 32);
			bool in = false;
			unsigned long error = 0;
			if (!Sup::Native::QueryHasCapability(sid, in, count, error))
			{
				return Line("call-caps", false, "token error " + std::to_string(error));
			}
			(in ? has : lacks) += std::string(" ") + kCallCaps[i].name;
		}
		return Line("call-caps", true, "in the token:" + (has.empty() ? std::string(" none") : has) + "; not:" +
			(lacks.empty() ? std::string(" none") : lacks) + "; " + std::to_string(count) + " capabilities");
	}

	std::string Hex(HRESULT hr)
	{
		char text[16];
		sprintf_s(text, "0x%08X", static_cast<unsigned>(hr));
		return text;
	}

	// The phone's own call UI (VoipCallCoordinator). WhatsApp passes a page URI
	// as the call's context, which the coordinator launches through a registered
	// VoIP agent; an outgoing call refused with E_INVALIDARG (0x80070057) is most
	// likely that missing agent, not the context string - so the probe tries a
	// URI-shaped context, and on a refusal the incoming path too, and reports
	// each HRESULT. The call, if it starts, is ended at once.
	std::string EndCall(ComPtr<IVoipPhoneCall> call, const char *how)
	{
		const HRESULT ended = call->NotifyCallEnded();
		return Line("call-ui", SUCCEEDED(ended), std::string(how) + " ok, ended " + Hex(ended));
	}

	std::string CheckCallUi()
	{
		ComPtr<IVoipCallCoordinatorStatics> statics;
		HRESULT hr = RoGetActivationFactory(HStringReference(L"Windows.Phone.Networking.Voip.VoipCallCoordinator").Get(),
			__uuidof(IVoipCallCoordinatorStatics), &statics);
		if (FAILED(hr))
		{
			return Line("call-ui", false, "no factory " + Hex(hr));
		}
		ComPtr<IInspectable> object;
		ComPtr<IVoipCallCoordinator> coordinator;
		hr = statics->GetDefault(&object);
		if (SUCCEEDED(hr))
		{
			hr = object.As(&coordinator);
		}
		if (FAILED(hr))
		{
			return Line("call-ui", false, "no coordinator " + Hex(hr));
		}
		// WhatsApp's context: /<page>.xaml?... - a page its VoIP agent can launch.
		HStringReference context(L"/CallScreenPage.xaml?selftest=1");
		HStringReference name(L"Sup");

		ComPtr<IInspectable> outObject;
		ComPtr<IVoipPhoneCall> call;
		const HRESULT outgoing = coordinator->RequestNewOutgoingCall(context.Get(), name.Get(), name.Get(), 1, &outObject);
		if (SUCCEEDED(outgoing) && SUCCEEDED(outObject.As(&call)))
		{
			return EndCall(call, "outgoing call");
		}

		// The incoming path WhatsApp uses when the app is in the foreground.
		ComPtr<IInspectable> inObject;
		const HRESULT incoming = coordinator->RequestNewIncomingCall(context.Get(), name.Get(), name.Get(), nullptr,
			name.Get(), nullptr, name.Get(), nullptr, 1, 45LL * 10000000LL, &inObject);
		if (SUCCEEDED(incoming) && SUCCEEDED(inObject.As(&call)))
		{
			return EndCall(call, "incoming call");
		}
		return Line("call-ui", false, "outgoing " + Hex(outgoing) + ", incoming " + Hex(incoming));
	}

	std::string CheckProximity()
	{
		std::string detail;
		const bool ok = Sup::Native::ProbeProximity(detail);
		return Line("proximity", ok, detail);
	}

	// One plain Winsock connect to ip:23, 3 s at most (a third session to CMD
	// Injector hangs): "connected" or the WSA error.
	std::string Telnet(const std::string &ip)
	{
		unsigned b[4];
		if (sscanf_s(ip.c_str(), "%u.%u.%u.%u", &b[0], &b[1], &b[2], &b[3]) != 4)
		{
			return Line("telnet", false, ip + " is not IPv4");
		}
		sockaddr_in addr = {};
		addr.sin_family = AF_INET;
		addr.sin_port = htons(23);
		// The phone SDK has no inet_pton.
		addr.sin_addr.s_addr = htonl((b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3]);
		SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (s == INVALID_SOCKET)
		{
			return Line("telnet", false, ip + ":23 socket WSA " + std::to_string(WSAGetLastError()));
		}
		u_long nonblocking = 1;
		ioctlsocket(s, FIONBIO, &nonblocking);
		int error = 0;
		if (connect(s, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0)
		{
			error = WSAGetLastError();
			if (error == WSAEWOULDBLOCK)
			{
				fd_set ok, failed;
				FD_ZERO(&ok);
				FD_ZERO(&failed);
				FD_SET(s, &ok);
				FD_SET(s, &failed);
				timeval wait = { 3, 0 };
				int n = select(0, nullptr, &ok, &failed, &wait);
				if (n == 0)
				{
					error = WSAETIMEDOUT;
				}
				else if (FD_ISSET(s, &failed))
				{
					int len = sizeof error;
					getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&error), &len);
				}
				else
				{
					error = 0;
				}
			}
		}
		closesocket(s);
		return Line("telnet", error == 0, ip + ":23 " + (error == 0 ? std::string("connected") : "WSA " + std::to_string(error)));
	}

	// Whether the sandbox lets the app reach CMD Injector: loopback, then each
	// of the phone's own IPv4 addresses (background setup §9.2 - a package not
	// deployed by VS may not reach 127.0.0.1).
	std::string CheckTelnet()
	{
		WSADATA wsa;
		int started = WSAStartup(MAKEWORD(2, 2), &wsa);
		if (started != 0)
		{
			return Line("telnet", false, "WSAStartup " + std::to_string(started));
		}
		std::string lines = Telnet("127.0.0.1");
		for (HostName^ host : NetworkInformation::GetHostNames())
		{
			if (host->Type == HostNameType::Ipv4 && host->IPInformation != nullptr)
			{
				lines += Telnet(sup::data::utf8(host->CanonicalName->Data(), host->CanonicalName->Length()));
			}
		}
		WSACleanup();
		return lines;
	}

	std::string Ms(ULONGLONG start)
	{
		return std::to_string(GetTickCount64() - start) + " ms";
	}

	std::string Failure(Platform::Exception^ e, ULONGLONG start)
	{
		char hr[16];
		sprintf_s(hr, "0x%08X", static_cast<unsigned>(e->HResult));
		std::string text = e->Message != nullptr ? sup::data::utf8(e->Message->Data(), e->Message->Length()) : std::string();
		for (size_t i = 0; i < text.size(); ++i)
		{
			if (text[i] == '\r' || text[i] == '\n')
			{
				text[i] = ' ';
			}
		}
		return std::string(hr) + " " + text + ", " + Ms(start);
	}

	// Cancels an asynchronous step still running after 15 s: a probe that hangs says so.
	Windows::System::Threading::ThreadPoolTimer^ Limit(Windows::Foundation::IAsyncInfo^ op)
	{
		Windows::Foundation::TimeSpan limit;
		limit.Duration = 15 * 10000000LL;
		return Windows::System::Threading::ThreadPoolTimer::CreateTimer(ref new Windows::System::Threading::TimerElapsedHandler(
			[op](Windows::System::Threading::ThreadPoolTimer^) { op->Cancel(); }), limit);
	}

	// One GET by the system's HTTP (Windows.Web.Http, as LocationPage asks for
	// its tiles): its status and size, or its HRESULT and message; text: the
	// body itself too (howsmyssl's JSON - the suites the phone offers).
	std::string HttpProbe(const char *name, const wchar_t *url, bool text = false)
	{
		const ULONGLONG start = GetTickCount64();
		try
		{
			auto http = ref new Windows::Web::Http::HttpClient();
			http->DefaultRequestHeaders->UserAgent->ParseAdd(L"Sup-WindowsPhone/0.1");
			auto op = http->GetAsync(ref new Windows::Foundation::Uri(ref new Platform::String(url)));
			auto timer = Limit(op);
			Windows::Web::Http::HttpResponseMessage^ r = create_task(op).get();
			if (text)
			{
				Platform::String^ s = create_task(r->Content->ReadAsStringAsync()).get();
				timer->Cancel();
				return Line(name, r->IsSuccessStatusCode, "status " + std::to_string(static_cast<int>(r->StatusCode)) + ", " +
					Ms(start) + ", " + sup::data::utf8(s->Data(), (std::min)(s->Length(), 2000u)));
			}
			Windows::Storage::Streams::IBuffer^ body = create_task(r->Content->ReadAsBufferAsync()).get();
			timer->Cancel();
			return Line(name, r->IsSuccessStatusCode, "status " + std::to_string(static_cast<int>(r->StatusCode)) + ", " +
				std::to_string(body->Length) + " bytes, " + Ms(start));
		}
		catch (Platform::Exception^ e)
		{
			return Line(name, false, Failure(e, start));
		}
		catch (const task_canceled &)
		{
			return Line(name, false, "no answer in 15 s");
		}
	}

	// A WinRT socket to host:443 - plain TCP, or TLS 1.2 - without the HTTP stack.
	std::string SocketProbe(const char *name, const wchar_t *host, Windows::Networking::Sockets::SocketProtectionLevel level)
	{
		const ULONGLONG start = GetTickCount64();
		try
		{
			auto socket = ref new Windows::Networking::Sockets::StreamSocket();
			auto op = socket->ConnectAsync(ref new HostName(ref new Platform::String(host)), L"443", level);
			auto timer = Limit(op);
			create_task(op).get();
			timer->Cancel();
			delete socket;  // closed
			return Line(name, true, "connected, " + Ms(start));
		}
		catch (Platform::Exception^ e)
		{
			return Line(name, false, Failure(e, start));
		}
		catch (const task_canceled &)
		{
			return Line(name, false, "no answer in 15 s");
		}
	}

	// The same tile by the core's own client (sup_http_get), the way that went through.
	std::string CoreHttpProbe(const char *name, const char *url, std::wstring caFile, std::wstring out)
	{
		const ULONGLONG start = GetTickCount64();
		const int r = sup_http_get(url, "Sup-WindowsPhone/0.1", caFile.c_str(), out.c_str());
		DeleteFileW(out.c_str());
		return Line(name, r == SUP_OK, "code " + std::to_string(r) + ", " + Ms(start));
	}

	// Which of the ways out works, side by side: the system's HTTP over TLS and
	// without it, to OSM and elsewhere; a WinRT socket to the tile server, plain
	// and with TLS; the core's client. All at once, 15 s at most each.
	std::string CheckHttp()
	{
		using Windows::Networking::Sockets::SocketProtectionLevel;
		const std::wstring caFile = std::wstring(Windows::ApplicationModel::Package::Current->InstalledLocation->Path->Data()) + L"\\cacert.pem";
		const std::wstring out = std::wstring(Windows::Storage::ApplicationData::Current->TemporaryFolder->Path->Data()) + L"\\http-probe.bin";
		std::vector<task<std::string> > probes;
		probes.push_back(create_task([]() { return HttpProbe("http-tile", L"https://tile.openstreetmap.org/0/0/0.png"); }));
		probes.push_back(create_task([]() { return HttpProbe("http-nominatim", L"https://nominatim.openstreetmap.org/status"); }));
		probes.push_back(create_task([]() { return HttpProbe("http-other", L"https://www.example.com/"); }));
		probes.push_back(create_task([]() { return HttpProbe("http-plain", L"http://example.com/"); }));
		// OSM's servers take only ECDHE-RSA with AES-GCM or ChaCha20 over TLS 1.2,
		// which 8.1's Schannel lacks (if the suites below confirm it); these OSM
		// tile servers take what it has: ECDHE-ECDSA-GCM (.de) or ECDHE-RSA-CBC.
		probes.push_back(create_task([]() { return HttpProbe("http-osmde", L"https://tile.openstreetmap.de/0/0/0.png"); }));
		probes.push_back(create_task([]() { return HttpProbe("http-osmhot", L"https://a.tile.openstreetmap.fr/hot/0/0/0.png"); }));
		probes.push_back(create_task([]() { return HttpProbe("http-carto", L"https://a.basemaps.cartocdn.com/rastertiles/voyager/0/0/0.png"); }));
		probes.push_back(create_task([]() { return HttpProbe("http-suites", L"https://www.howsmyssl.com/a/check", true); }));
		probes.push_back(create_task([]() { return SocketProbe("tcp-tile", L"tile.openstreetmap.org", SocketProtectionLevel::PlainSocket); }));
		probes.push_back(create_task([]() { return SocketProbe("tls-tile", L"tile.openstreetmap.org", SocketProtectionLevel::Tls12); }));
		// Three in a row on one thread: baileys keeps the connection, so a slow
		// first and quick others is the setup (connect, TLS, cacert.pem), all
		// slow is each request. On the PC: 0.4 s, then 0.07 s each.
		probes.push_back(create_task([caFile, out]()
		{
			return CoreHttpProbe("core-tile", "https://tile.openstreetmap.org/0/0/0.png", caFile, out) +
				CoreHttpProbe("core-tile2", "https://tile.openstreetmap.org/1/0/0.png", caFile, out) +
				CoreHttpProbe("core-tile3", "https://tile.openstreetmap.org/1/1/0.png", caFile, out);
		}));
		// baileys tries the addresses in getaddrinfo's order (IPv6 among them)
		// and a pending connect waits out the whole deadline without trying the
		// next: is OSM's IPv6 reachable here?
		probes.push_back(create_task([]() { return SocketProbe("tcp-tile-v6", L"2a04:4e42::347", SocketProtectionLevel::PlainSocket); }));
		probes.push_back(create_task([]() { return SocketProbe("tcp-tile-v4", L"151.101.1.91", SocketProtectionLevel::PlainSocket); }));
		std::string lines;
		for (size_t i = 0; i < probes.size(); ++i)
		{
			try
			{
				lines += probes[i].get();
			}
			catch (...)
			{
				lines += Line("http", false, "probe " + std::to_string(i) + " threw");
			}
		}
		return lines;
	}

	std::string Guarded(const char *name, std::string (*check)())
	{
		try
		{
			return check();
		}
		catch (const std::exception &e)
		{
			return Line(name, false, e.what());
		}
		catch (...)
		{
			return Line(name, false, "unknown exception");
		}
	}
}

void Sup::Services::RunAppSelfTest(std::function<void(const std::string &report)> done)
{
	// The streams are activated from here, the UI thread, as a call's are.
	std::function<std::string()> callAudio = CallAudio::Probe();
	create_task([callAudio]() -> std::string
	{
		std::string audio;
		try
		{
			audio = callAudio();
		}
		catch (...)
		{
			audio = Line("call-audio", false, "exception");
		}
		return Guarded("supd", &CheckSupd) +
			Guarded("app-thread", &CheckThread) +
			Guarded("sqlite", &CheckSqlite) +
			Guarded("appcontainer", &CheckAppContainer) +
			Guarded("call-caps", &CheckCallCaps) +
			Guarded("call-ui", &CheckCallUi) +
			Guarded("proximity", &CheckProximity) +
			audio +
			Guarded("telnet", &CheckTelnet) +
			Guarded("http", &CheckHttp) +
			CallAudio::RecentLog() +
			LiveTile::Report();
	}).then([done](task<std::string> checks)
	{
		std::string report;
		try
		{
			report = checks.get();
		}
		catch (...)
		{
			report = "app self-test crashed\n";
		}
		done(report);
	}, task_continuation_context::use_current());
}
