//
// PickerContinuation.cpp
//

#include "pch.h"
#include "Services\PickerContinuation.h"
#include "Pages\CropPage.xaml.h"
#include "Data\rows.h"
#include "Data\utf.h"
#include "Services\AppHost.h"
#include "Services\Format.h"

#include <cwctype>
#include <string>

using namespace Sup::Services;

using namespace concurrency;
using namespace Platform;
using namespace Windows::ApplicationModel::Activation;
using namespace Windows::Foundation::Collections;
using namespace Windows::Storage;
using namespace Windows::Storage::Pickers;

namespace
{
	std::wstring Lower(String^ s)
	{
		std::wstring out(s->Data(), s->Length());
		for (size_t i = 0; i < out.size(); ++i)
		{
			out[i] = static_cast<wchar_t>(std::towlower(out[i]));
		}
		return out;
	}

	// MsgType for the file: by the tile, and for the album's by its extension.
	int TypeOf(int kind, String^ name)
	{
		if (kind == PickerContinuation::Document)
		{
			return static_cast<int>(sup::data::MsgType::Document);
		}
		if (kind == PickerContinuation::Audio)
		{
			return static_cast<int>(sup::data::MsgType::Audio);
		}
		const std::wstring n = Lower(name);
		const size_t dot = n.rfind(L'.');
		const std::wstring ext = dot == std::wstring::npos ? std::wstring() : n.substr(dot);
		const bool video = ext == L".mp4" || ext == L".3gp" || ext == L".mov" || ext == L".wmv";
		return static_cast<int>(video ? sup::data::MsgType::Video : sup::data::MsgType::Image);
	}

	// A Lumia 1020 keeps a 5 MP photo for the gallery, which is what the picker
	// offers, and the full one (34 or 38 MP) beside it as "<name>__highres.jpg".
	// The full one is sent when it is there. Only the camera's own "WP_" files
	// are tried: a missing file is an exception here (8.1 has no TryGetItemAsync).
	task<StorageFile^> FullResolution(StorageFile^ picked)
	{
		const std::wstring path(picked->Path->Data(), picked->Path->Length());
		const std::wstring name = Lower(picked->Name);
		const size_t dot = path.rfind(L'.');
		const size_t slash = path.rfind(L'\\');
		if (name.compare(0, 3, L"wp_") != 0 || name.find(L"__highres") != std::wstring::npos ||
			dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash))
		{
			return create_task([picked]() { return picked; });
		}
		const std::wstring full = path.substr(0, dot) + L"__highres" + path.substr(dot);
		return create_task(StorageFile::GetFileFromPathAsync(ref new String(full.c_str())))
			.then([picked](task<StorageFile^> t) -> StorageFile^
		{
			try
			{
				return t.get();
			}
			catch (Exception^)
			{
				return picked;
			}
		});
	}
}

void PickerContinuation::Pick(String^ jid, Kind kind)
{
	auto picker = ref new FileOpenPicker();
	switch (kind)
	{
	case ProfilePhoto:
	case Sticker:
	case GroupPhoto:
		picker->SuggestedStartLocation = PickerLocationId::PicturesLibrary;
		picker->ViewMode = PickerViewMode::Thumbnail;
		picker->FileTypeFilter->Append(L".jpg");
		picker->FileTypeFilter->Append(L".jpeg");
		picker->FileTypeFilter->Append(L".png");
		break;
	case Picture:
		// The phone's picker of the camera roll has the camera's button in it.
		picker->SuggestedStartLocation = PickerLocationId::PicturesLibrary;
		picker->ViewMode = PickerViewMode::Thumbnail;
		picker->FileTypeFilter->Append(L".jpg");
		picker->FileTypeFilter->Append(L".jpeg");
		picker->FileTypeFilter->Append(L".png");
		picker->FileTypeFilter->Append(L".mp4");
		break;
	case Audio:
		picker->SuggestedStartLocation = PickerLocationId::MusicLibrary;
		picker->FileTypeFilter->Append(L".mp3");
		picker->FileTypeFilter->Append(L".m4a");
		picker->FileTypeFilter->Append(L".wav");
		picker->FileTypeFilter->Append(L".aac");
		break;
	default:
		picker->SuggestedStartLocation = PickerLocationId::DocumentsLibrary;
		picker->FileTypeFilter->Append(L"*");
		break;
	}
	if (!jid->IsEmpty())
	{
		picker->ContinuationData->Insert(L"jid", jid);
	}
	picker->ContinuationData->Insert(L"kind", static_cast<int>(kind));
	picker->PickSingleFileAndContinue();
}

String^ PickerContinuation::JidOf(FileOpenPickerContinuationEventArgs^ args)
{
	ValueSet^ data = args->ContinuationData;
	String^ jid = data != nullptr && data->HasKey(L"jid") ? dynamic_cast<String^>(data->Lookup(L"jid")) : nullptr;
	return jid != nullptr ? jid : L"";
}

void PickerContinuation::Continue(FileOpenPickerContinuationEventArgs^ args)
{
	String^ jid = JidOf(args);
	ValueSet^ data = args->ContinuationData;
	const int kind = data != nullptr && data->HasKey(L"kind") ? safe_cast<int>(data->Lookup(L"kind")) : static_cast<int>(Document);
	if ((jid->IsEmpty() && kind != ProfilePhoto && kind != GroupPhoto) || args->Files->Size == 0)
	{
		return;  // not ours, or the picker was left without a pick
	}
	StorageFile^ picked = args->Files->GetAt(0);
	const int type = TypeOf(kind, picked->Name);
	const bool photo = kind == Picture && type == static_cast<int>(sup::data::MsgType::Image);
	task<StorageFile^> source = photo ? FullResolution(picked) : create_task([picked]() { return picked; });
	source.then([](StorageFile^ file)
	{
		return create_task(ApplicationData::Current->LocalFolder->CreateFolderAsync(L"sup", CreationCollisionOption::OpenIfExists))
			.then([](StorageFolder^ sup)
		{
			return sup->CreateFolderAsync(L"outbox", CreationCollisionOption::OpenIfExists);
		}).then([file](StorageFolder^ outbox)
		{
			// "<ms>-<name>": two picks of one file do not overwrite each other.
			return file->CopyAsync(outbox, Format::NowMs().ToString() + L"-" + file->Name, NameCollisionOption::GenerateUniqueName);
		});
	}).then([jid, type, kind](task<StorageFile^> t)
	{
		StorageFile^ copy;
		try
		{
			copy = t.get();
		}
		catch (Exception^)
		{
			return;  // the file went away or could not be read
		}
		const std::string path = sup::data::utf8(copy->Path->Data(), copy->Path->Length());
		if (kind == GroupPhoto)
		{
			// Its square is chosen on CropPage, which gives it to the new group's page ("@group|<path>").
			auto frame = dynamic_cast<Windows::UI::Xaml::Controls::Frame^>(Windows::UI::Xaml::Window::Current->Content);
			if (frame != nullptr)
			{
				frame->Navigate(Sup::Pages::CropPage::typeid, L"@group|" + copy->Path);
			}
			return;
		}
		if (kind == ProfilePhoto || kind == Sticker)
		{
			// Its square is chosen on CropPage, which sends it ("<jid>|<path>": a sticker for that chat);
			// no frame (never seen): a profile photo's centre, by baileys.
			auto frame = dynamic_cast<Windows::UI::Xaml::Controls::Frame^>(Windows::UI::Xaml::Window::Current->Content);
			String^ parameter = kind == Sticker ? jid + L"|" + copy->Path : copy->Path;
			if ((frame == nullptr || !frame->Navigate(Sup::Pages::CropPage::typeid, parameter)) && kind == ProfilePhoto)
			{
				AppHost::Current().Client().UpdateProfile(sup::wire::UpdateProfile::Photo, path);
			}
			return;
		}
		AppHost::Current().Client().SendMedia(sup::data::utf8(jid->Data(), jid->Length()), path, type, std::string());
	});
}
