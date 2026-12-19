#include "pch.h"
#include "Services\LogExport.h"

#include <algorithm>
#include <vector>

#include "logredact.h"

using namespace concurrency;
using namespace Platform;
using namespace Windows::Foundation::Collections;
using namespace Windows::Storage;

namespace
{
	// The whole file, or nothing when it is not there.
	std::vector<unsigned char> ReadShared(const std::wstring &path)
	{
		std::vector<unsigned char> data;
		HANDLE h = CreateFile2(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			OPEN_EXISTING, nullptr);
		if (h == INVALID_HANDLE_VALUE)
		{
			return data;
		}
		FILE_STANDARD_INFO info;
		if (GetFileInformationByHandleEx(h, FileStandardInfo, &info, sizeof info) && info.EndOfFile.QuadPart > 0
			&& info.EndOfFile.QuadPart < (64 << 20))
		{
			data.resize(static_cast<size_t>(info.EndOfFile.QuadPart));
			DWORD got = 0;
			if (!ReadFile(h, &data[0], static_cast<DWORD>(data.size()), &got, nullptr))
			{
				got = 0;
			}
			data.resize(got);
		}
		CloseHandle(h);
		return data;
	}

	// Two files a launch: the last five launches are kept.
	const unsigned kKeep = 10;

	struct Logs
	{
		std::vector<unsigned char> supd, core;
	};

	task<void> Save(StorageFolder^ folder, String^ name, const std::vector<unsigned char> &data)
	{
		if (data.empty())
		{
			return task_from_result();
		}
		// Again here: lines written before the logs masked them.
		const std::string text = sup::logredact::redactIds(std::string(data.begin(), data.end()));
		auto bytes = ref new Array<unsigned char>(reinterpret_cast<unsigned char *>(const_cast<char *>(text.data())),
			static_cast<unsigned>(text.size()));
		return create_task(folder->CreateFileAsync(name, CreationCollisionOption::GenerateUniqueName))
			.then([bytes](StorageFile^ file)
		{
			return create_task(FileIO::WriteBytesAsync(file, bytes));
		});
	}
}

void Sup::Services::LogExport::Run()
{
	const std::wstring dir = std::wstring(ApplicationData::Current->LocalFolder->Path->Data()) + L"\\sup\\logs\\";
	SYSTEMTIME t;
	GetLocalTime(&t);
	wchar_t stamp[32];
	swprintf_s(stamp, L"%04u-%02u-%02u_%02u_%02u_%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
	String^ prefix = ref new String(stamp);

	auto logs = std::make_shared<Logs>();
	create_task([dir, logs]()
	{
		logs->supd = ReadShared(dir + L"supd.log");
		logs->core = ReadShared(dir + L"core.log");
	}).then([logs]()
	{
		if (logs->supd.empty() && logs->core.empty())
		{
			cancel_current_task();
		}
		return create_task(KnownFolders::DocumentsLibrary->CreateFolderAsync(L"Sup logs",
			CreationCollisionOption::OpenIfExists));
	}, task_continuation_context::use_arbitrary()).then([prefix, logs](StorageFolder^ folder)
	{
		return Save(folder, prefix + L"-SUPD.log", logs->supd).then([folder, prefix, logs]()
		{
			return Save(folder, prefix + L"-CORE.log", logs->core);
		}).then([folder]()
		{
			return create_task(folder->GetFilesAsync());
		});
	}, task_continuation_context::use_arbitrary()).then([](IVectorView<StorageFile^>^ files)
	{
		// Names start with the time, so the newest sort last.
		std::vector<StorageFile^> all;
		for (unsigned i = 0; i < files->Size; ++i)
		{
			all.push_back(files->GetAt(i));
		}
		std::sort(all.begin(), all.end(), [](StorageFile^ a, StorageFile^ b)
		{
			return String::CompareOrdinal(a->Name, b->Name) < 0;
		});
		std::vector<task<void>> deletes;
		for (size_t i = 0; i + kKeep < all.size(); ++i)
		{
			deletes.push_back(create_task(all[i]->DeleteAsync()));
		}
		return deletes.empty() ? task_from_result() : when_all(deletes.begin(), deletes.end());
	}, task_continuation_context::use_arbitrary()).then([](task<void> done)
	{
		try
		{
			done.get();
		}
		catch (task_canceled &)
		{
			// no logs yet: a first launch
		}
		catch (Exception^ e)
		{
			OutputDebugStringW((L"LogExport: " + e->Message + L"\n")->Data());
		}
	}, task_continuation_context::use_arbitrary());
}
