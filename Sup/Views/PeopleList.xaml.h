//
// PeopleList.xaml.h
// The main page's people tab (modern Metro §6.1): 2.16's favorites and all
// in one list. WhatsApp's people (the app's ContactListModel, sup.db) in
// letter groups (ViewModels/ContactGroups), shown as soon as the model has
// them; after them one group of the address book's people who are not on
// WhatsApp - none of their numbers is a JID of sup.db's people
// (Data/phonematch onWhatsApp, by our own JID's country). The book
// (ViewModels/PhoneContacts) is read when the tab is first shown
// (EnsureLoaded, from the page) and after a resume - at once if the tab is on
// screen (SetOnScreen's test), else when it is next shown: Data/reloadgate
// says when, since a cached page resumes on every screen unlock. A refusal
// or failure leaves the book's group out and says why under the list
// (ErrorReadingContacts with the reason). The last answer is kept, so a
// change of sup.db's people or of the language groups it again without
// reading the book. A book row does nothing on a tap: Sup has no invitations
// yet.
//
// The book's rows are filled in ContainerContentChanging, not by {Binding}:
// phase 0 the name, phase 1 the picture - opened from the contact's thumbnail
// and decoded at its size on the glass; a row recycled before it arrives
// keeps its own (the image's Tag says whose it is). The hardware back key
// zooms the jump list back in (HandleBack). UI thread only.
//

#pragma once

#include <functional>

#include "Data\reloadgate.h"
#include "Views\PeopleList.g.h"

namespace Sup
{
	namespace Views
	{
		// WhatsApp's people (ContactItem) and the book's (PhoneContactItem), each its row.
		[Windows::Foundation::Metadata::WebHostHidden]
		public ref class PeopleTemplateSelector sealed : Windows::UI::Xaml::Controls::DataTemplateSelector
		{
		public:
			property Windows::UI::Xaml::DataTemplate^ Person;
			property Windows::UI::Xaml::DataTemplate^ Book;

		protected:
			virtual Windows::UI::Xaml::DataTemplate^ SelectTemplateCore(Platform::Object^ item) override;
			virtual Windows::UI::Xaml::DataTemplate^ SelectTemplateCore(Platform::Object^ item,
				Windows::UI::Xaml::DependencyObject^ container) override;
		};

		public ref class PeopleList sealed
		{
		public:
			PeopleList();

		internal:
			// The tab came on screen: read the address book if it is due.
			void EnsureLoaded();
			// Whether the tab is the one on screen (asked on Resuming).
			void SetOnScreen(std::function<bool()> onScreen) { _onScreen = onScreen; }
			// The jump list is open: zoom back in and say so (the back key is used).
			bool HandleBack();

		private:
			void Load();
			void Show();
			void OnRowChanging(Windows::UI::Xaml::Controls::ListViewBase^ sender,
				Windows::UI::Xaml::Controls::ContainerContentChangingEventArgs^ args);
			// A held contact row: "pin to Start" for that single contact (his own
			// tile, his picture, opens straight into his chat). Book rows have no
			// JID, so nothing is offered for them.
			void OnRowHolding(Platform::Object^ sender, Windows::UI::Xaml::Input::HoldingRoutedEventArgs^ e);
			void ShowContactTileMenu(Sup::ViewModels::ContactItem^ contact, Windows::UI::Xaml::FrameworkElement^ at);

			sup::data::ReloadGate _gate;
			std::function<bool()> _onScreen;
			Windows::Foundation::Collections::IVector<Platform::Object^>^ _book;  // the book's last answer
			Platform::String^ _error;                                            // or its failure
			int _contactsSubscription;  // ContactListModel's, while on screen
			int _languageSubscription;  // Localizer's, while on screen
			bool _loading;    // a Load is under way
			int _decodeWidth; // the picture's width in physical pixels
			Windows::Foundation::EventRegistrationToken _resumingToken;
			bool _attached;
		};
	}
}
