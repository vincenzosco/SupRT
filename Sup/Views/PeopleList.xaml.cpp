//
// PeopleList.xaml.cpp
//

#include "pch.h"
#include "Views\PeopleList.xaml.h"
#include "Data\phonematch.h"
#include "Data\utf.h"
#include "Data\tileid.h"
#include "Services\AppHost.h"
#include "ViewModels\ContactGroups.h"
#include "Views\JumpGrid.h"
#include "ViewModels\PhoneContacts.h"

#include <cmath>
#include <set>

using namespace Sup::Views;
using namespace Sup::Services;
using namespace Sup::ViewModels;

using namespace concurrency;
using namespace Platform;
using namespace Windows::Foundation;
using namespace Windows::Foundation::Collections;
using namespace Windows::Storage::Streams;
using namespace Windows::UI::Core;
using namespace Windows::UI::Xaml;
using namespace Windows::UI::Xaml::Controls;
using namespace Windows::UI::Xaml::Data;
using namespace Windows::UI::Xaml::Media::Imaging;

namespace
{
	Windows::UI::Xaml::Visibility Shown(bool shown)
	{
		return shown ? Windows::UI::Xaml::Visibility::Visible : Windows::UI::Xaml::Visibility::Collapsed;
	}

	String^ Str(const std::string &utf8)
	{
		const std::wstring s = sup::data::utf16(utf8);
		return ref new String(s.c_str(), static_cast<unsigned>(s.size()));
	}

	void Ignore(concurrency::task<bool> t)
	{
		try
		{
			t.get();
		}
		catch (Exception^)
		{
		}
	}
}

DataTemplate^ PeopleTemplateSelector::SelectTemplateCore(Object^ item)
{
	return dynamic_cast<PhoneContactItem^>(item) != nullptr ? Book : Person;
}

DataTemplate^ PeopleTemplateSelector::SelectTemplateCore(Object^ item, DependencyObject^ container)
{
	(void) container;
	return SelectTemplateCore(item);
}

PeopleList::PeopleList()
	: _contactsSubscription(0), _languageSubscription(0), _loading(false), _decodeWidth(0), _attached(false)
{
	InitializeComponent();
	JumpGrid::Fit(Letters);
	People->ContainerContentChanging +=
		ref new TypedEventHandler<ListViewBase^, ContainerContentChangingEventArgs^>(this, &PeopleList::OnRowChanging);
	WeakReference weak(this);
	Loaded += ref new RoutedEventHandler([weak](Object^, RoutedEventArgs^)
	{
		PeopleList^ self = weak.Resolve<PeopleList>();
		if (self == nullptr || self->_attached)
		{
			return;
		}
		self->_attached = true;
		self->_resumingToken = Application::Current->Resuming += ref new EventHandler<Object^>([weak](Object^, Object^)
		{
			PeopleList^ list = weak.Resolve<PeopleList>();
			if (list == nullptr)
			{
				return;
			}
			// Back from the background: the address book may have changed.
			list->Dispatcher->RunAsync(CoreDispatcherPriority::Normal, ref new DispatchedHandler([weak]()
			{
				PeopleList^ again = weak.Resolve<PeopleList>();
				if (again != nullptr && again->_gate.resumed(again->_onScreen && again->_onScreen()))
				{
					again->Load();
				}
			}));
		});
		// Another alphabet, another error text, sup.db's people changed: the
		// kept book again, not read anew.
		auto show = [weak]()
		{
			if (PeopleList^ list = weak.Resolve<PeopleList>())
			{
				list->Show();
			}
		};
		self->_languageSubscription = AppHost::Current().Localizer().Subscribe(show);
		self->_contactsSubscription = AppHost::Current().Contacts().Subscribe(show);
		self->Show();
	});
	Unloaded += ref new RoutedEventHandler([weak](Object^, RoutedEventArgs^)
	{
		PeopleList^ self = weak.Resolve<PeopleList>();
		if (self != nullptr && self->_attached)
		{
			Application::Current->Resuming -= self->_resumingToken;
			AppHost::Current().Localizer().Unsubscribe(self->_languageSubscription);
			AppHost::Current().Contacts().Unsubscribe(self->_contactsSubscription);
			self->_languageSubscription = self->_contactsSubscription = 0;
			self->_attached = false;
		}
	});
}

void PeopleList::EnsureLoaded()
{
	if (_gate.shown())
	{
		Load();
	}
}

bool PeopleList::HandleBack()
{
	if (Zoom->Visibility == Windows::UI::Xaml::Visibility::Visible && !Zoom->IsZoomedInViewActive)
	{
		Zoom->ToggleActiveView();
		return true;
	}
	return false;
}

void PeopleList::Load()
{
	if (_loading)
	{
		return;
	}
	_loading = true;
	WeakReference weak(this);
	PhoneContacts::Load([weak](IVector<Object^>^ people, String^ error)
	{
		if (PeopleList^ self = weak.Resolve<PeopleList>())
		{
			self->_loading = false;
			self->_book = people;
			self->_error = error;
			self->Show();
		}
	});
}

void PeopleList::Show()
{
	AppHost &host = AppHost::Current();
	ContactListModel &contacts = host.Contacts();
	const bool loaded = contacts.IsLoaded();
	Loading->Visibility = Shown(!loaded);
	Zoom->Visibility = Shown(loaded);
	if (!loaded)
	{
		return;
	}
	Localizer &loc = host.Localizer();
	auto people = contacts.Items();
	auto groups = ContactGroups::Group(people, [](Object^ item)
	{
		return safe_cast<ContactItem^>(item)->Name;
	});
	// The book's people none of whose numbers is one of sup.db's people.
	if (_book != nullptr)
	{
		std::set<std::string> known;
		for (unsigned i = 0; i < people->Size; ++i)
		{
			String^ jid = safe_cast<ContactItem^>(people->GetAt(i))->Jid;
			known.insert(sup::data::utf8(jid->Data(), jid->Length()));
		}
		const std::string me = sup::data::bareJid(host.Client().CurrentState().me);
		auto book = ref new ContactGroup(L"\x260E", loc.GetLower(L"SupPeopleNotOnWhatsApp"));
		for (unsigned i = 0; i < _book->Size; ++i)
		{
			auto person = safe_cast<PhoneContactItem^>(_book->GetAt(i));
			if (!sup::data::onWhatsApp(person->Numbers, me, known))
			{
				book->Items->Append(person);
			}
		}
		groups->Append(book);
	}
	auto source = safe_cast<CollectionViewSource^>(Resources->Lookup(L"Groups"));
	source->Source = groups;
	Letters->ItemsSource = source->View->CollectionGroups;
	Count->Text = loc.GetPlural(L"NumOfFavsPlural", people->Size);
	Error->Visibility = Shown(_book == nullptr && _error != nullptr);
	if (_error != nullptr)
	{
		// ContactsPage.ExceptionReadingContacts: string.Format(ErrorReadingContacts, e.Message).
		std::wstring text = loc.Get(L"ErrorReadingContacts")->Data();
		const size_t at = text.find(L"{0}");
		if (at != std::wstring::npos)
		{
			text.replace(at, 3, _error->Data());
		}
		Error->Text = ref new String(text.c_str());
	}
}

void PeopleList::OnRowChanging(ListViewBase^ sender, ContainerContentChangingEventArgs^ args)
{
	(void) sender;
	// The book's rows only: WhatsApp's people are UserItemControls bound to their item.
	auto row = dynamic_cast<Grid^>(args->ItemContainer->ContentTemplateRoot);
	if (row == nullptr || (!args->InRecycleQueue && dynamic_cast<PhoneContactItem^>(args->Item) == nullptr))
	{
		return;
	}
	auto picture = safe_cast<Image^>(safe_cast<Grid^>(row->Children->GetAt(0))->Children->GetAt(1));
	if (args->InRecycleQueue)
	{
		picture->Source = nullptr;
		picture->Tag = nullptr;
		return;
	}
	auto person = safe_cast<PhoneContactItem^>(args->Item);
	if (args->Phase == 0)
	{
		safe_cast<TextBlock^>(row->Children->GetAt(1))->Text = person->Name;
		picture->Source = nullptr;
		picture->Tag = person;
		if (person->Thumbnail != nullptr)
		{
			args->RegisterUpdateCallback(
				ref new TypedEventHandler<ListViewBase^, ContainerContentChangingEventArgs^>(this, &PeopleList::OnRowChanging));
		}
		args->Handled = true;
		return;
	}
	// Phase 1: the contact's picture, at 54.4 DIP in the screen's pixels.
	if (_decodeWidth == 0)
	{
		const double scale = Windows::Graphics::Display::DisplayInformation::GetForCurrentView()->RawPixelsPerViewPixel;
		_decodeWidth = static_cast<int>(std::ceil(54.4 * scale));
	}
	const int width = _decodeWidth;
	create_task(person->Thumbnail->OpenReadAsync()).then([picture, person, width](IRandomAccessStreamWithContentType^ stream)
	{
		if (picture->Tag != person)
		{
			return create_task([]() {});  // the row shows someone else now
		}
		auto bitmap = ref new BitmapImage();
		bitmap->DecodePixelWidth = width;
		picture->Source = bitmap;
		return create_task(bitmap->SetSourceAsync(stream));
	}, task_continuation_context::use_current()).then([](task<void> t)
	{
		try
		{
			t.get();
		}
		catch (Exception^)
		{
			// No picture: the default stays under it.
		}
	});
	args->Handled = true;
}

	void PeopleList::OnRowHolding(Platform::Object^ sender, Windows::UI::Xaml::Input::HoldingRoutedEventArgs^ e)
	{
		(void) sender;
		if (e->HoldingState != Windows::UI::Input::HoldingState::Started)
		{
			return;
		}
		// Walk up from the held element to the row whose DataContext is a
		// ContactItem (a WhatsApp person - only those have a JID to pin).
		Windows::UI::Xaml::FrameworkElement^ row = dynamic_cast<Windows::UI::Xaml::FrameworkElement^>(e->OriginalSource);
		while (row != nullptr)
		{
			auto contact = dynamic_cast<ContactItem^>(row->DataContext);
			if (contact != nullptr)
			{
				ShowContactTileMenu(contact, row);
				e->Handled = true;
				return;
			}
			row = dynamic_cast<Windows::UI::Xaml::FrameworkElement^>(
				Windows::UI::Xaml::Media::VisualTreeHelper::GetParent(row));
		}
		// A PhoneContactItem (address book, not on WhatsApp): nothing to pin.
	}

	void PeopleList::ShowContactTileMenu(ContactItem^ contact, Windows::UI::Xaml::FrameworkElement^ at)
	{
		using namespace Windows::UI::StartScreen;
		Localizer &loc = AppHost::Current().Localizer();
		String^ jid = contact->Jid;
		String^ title = contact->Name;
		String^ tileId = Str(sup::data::chatTileId(sup::data::utf8(jid->Data(), jid->Length())));
		const bool onStart = SecondaryTile::Exists(tileId);
		String^ logo = contact->AvatarUri->IsEmpty() ? L"ms-appx:///Assets/Square150x150Logo.png" : contact->AvatarUri;
		auto menu = ref new MenuFlyout();
		auto item = ref new MenuFlyoutItem();
		item->Text = loc.GetLower(onStart ? L"SupUnpinFromStart" : L"SupPinToStart");
		item->IsEnabled = true;
		item->Click += ref new RoutedEventHandler([tileId, onStart, title, jid, logo, contact](Object^, RoutedEventArgs^)
		{
			SecondaryTile^ tile;
			if (onStart) {
				tile = ref new SecondaryTile(tileId);
			} else {
				tile = ref new SecondaryTile(tileId, title, jid, ref new Uri(L"ms-appx:///"), TileSize::Square150x150);
				tile->DisplayName = title;
				tile->ShortName = title;
				// Logo su tutte le dimensioni per non sgranare su medium/large
				tile->VisualElements->Square150x150Logo = ref new Uri(logo);
				if (!contact->AvatarUri->IsEmpty())
					tile->VisualElements->Square310x310Logo = ref new Uri(logo);
			}
			concurrency::create_task(onStart ? tile->RequestDeleteAsync() : tile->RequestCreateAsync()).then(&Ignore);
		});
		menu->Items->Append(item);
		menu->ShowAt(at);
	}
