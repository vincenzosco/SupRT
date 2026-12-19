//
// App.xaml.cpp
// Implementation of the App class: the template's launch and suspension, plus
// AppHost (the core and the control client) started once per process.
//

#include "pch.h"
#include "Controls\BarRoom.h"
#include "Controls\Loc.h"
#include "Controls\Motion.h"
#include "Controls\Overlay.h"
#include "Controls\QuietTransitionInfo.h"
#include "Pages\CallScreenPage.xaml.h"
#include "Pages\ChatMediaPage.xaml.h"
#include "Pages\ChatPage.xaml.h"
#include "Pages\MainPage.xaml.h"
#include "Pages\MediaListPage.xaml.h"
#include "Pages\NewGroupPage.xaml.h"
#include "Pages\SetupPage.xaml.h"
#include "Services\AppHost.h"
#include "Services\LogExport.h"
#include "Services\PickerContinuation.h"
#include "Views\InAppBanner.xaml.h"

using namespace Sup;
using namespace Sup::Common;

using namespace concurrency;
using namespace Platform;
using namespace Windows::ApplicationModel;
using namespace Windows::ApplicationModel::Activation;
using namespace Windows::Foundation;
using namespace Windows::UI::Xaml::Interop;
using namespace Windows::UI::Xaml;
using namespace Windows::UI::Xaml::Controls;
using namespace Windows::UI::Xaml::Media::Animation;
using namespace Windows::UI::Xaml::Navigation;

namespace
{
	Sup::Services::UiTheme g_launchTheme = Sup::Services::UiTheme::Dark;
}

Sup::Services::UiTheme App::LaunchTheme()
{
	return g_launchTheme;
}

App::App()
{
	// What was not handled, into the debugger's output before the generated
	// handler breaks (or the phone closes the app): a crash report without
	// this had the breakpoint and nothing of the error.
	UnhandledException += ref new UnhandledExceptionEventHandler([](Object^, UnhandledExceptionEventArgs^ e)
	{
		wchar_t code[16];
		swprintf_s(code, L"%08X", static_cast<unsigned>(e->Exception.Value));
		OutputDebugStringW((std::wstring(L"Sup unhandled: 0x") + code + L" " + e->Message->Data() + L"\n").c_str());
	});

	// The theme before any XAML: Application::RequestedTheme throws once the
	// constructor is over, and a live switch would mean building every page
	// anew - so a new choice shows from the next launch (Settings). AppHost
	// does not exist yet: a Settings of our own, over the same values.
	{
		Services::Settings settings;
		g_launchTheme = settings.Theme();
	}
	if (g_launchTheme == Services::UiTheme::Light)
	{
		RequestedTheme = ApplicationTheme::Light;
	}
	else if (g_launchTheme != Services::UiTheme::System)
	{
		RequestedTheme = ApplicationTheme::Dark;
	}
	// Our dependency properties, before any XAML can use them.
	Controls::Loc::Register();
	Controls::FlowButton::Register();
	Controls::ChatItemControl::Register();
	Controls::UserItemControl::Register();
	Controls::MediaCell::Register();
	Controls::MessageBubble::Register();
	InitializeComponent();
	Suspending += ref new SuspendingEventHandler(this, &App::OnSuspending);
	Resuming += ref new EventHandler<Object^>(this, &App::OnResuming);
}

void App::OnLaunched(LaunchActivatedEventArgs^ e)
{
#if _DEBUG
	if (IsDebuggerPresent())
	{
		DebugSettings->EnableFrameRateCounter = true;
	}
#endif
	Open(e, e->Arguments, L"");
}

void App::OnActivated(IActivatedEventArgs^ e)
{
	Application::OnActivated(e);
	if (e->Kind != ActivationKind::PickFileContinuation)
	{
		return;
	}
	auto picked = safe_cast<FileOpenPickerContinuationEventArgs^>(e);
	// The services first (a cold start brings them up here): the send queues
	// in the control client until the core is open.
	// A photo for our status (the statuses tab, Views/StatusGrid) is no chat to come back to.
	String^ chat = Services::PickerContinuation::JidOf(picked);
	Open(e, L"", chat == L"status@broadcast" ? L"" : chat);
	Services::PickerContinuation::Continue(picked);
}

// Black is the dark theme with Sup's chrome black as the page (the phone's
// own bars and menus keep theirs): the one WaChromeBrush of the app,
// recoloured, so XAML and code see it. Not in App::App: no XAML object can be
// made or changed there yet on the phone - Colors::Black, a new brush and the
// parsed one's Color all threw E_UNEXPECTED (0x8000FFFF), and the app never
// started on Black. Here, before the first page looks the brush up, it can.
void App::ApplyLaunchTheme()
{
	if (g_launchTheme != Services::UiTheme::Black)
	{
		return;
	}
	try
	{
		safe_cast<Windows::UI::Xaml::Media::SolidColorBrush^>(Resources->Lookup(L"WaChromeBrush"))->Color =
			Windows::UI::Colors::Black;
	}
	catch (Exception^ ex)
	{
		// The dark theme's grey then, rather than no app.
		wchar_t code[16];
		swprintf_s(code, L"%08X", static_cast<unsigned>(ex->HResult));
		OutputDebugStringW((std::wstring(L"Sup black theme: 0x") + code + L"\n").c_str());
	}
}

void App::Open(IActivatedEventArgs^ e, String^ arguments, String^ chat)
{
	// A toast's tap: launch is its chat's JID (SupDaemon/toastinfo). Running,
	// the chat comes over the main page now; a cold start opens it as a
	// picker's return does, below.
	auto rootFrame = dynamic_cast<Frame^>(Window::Current->Content);
	if (rootFrame != nullptr)
	{
		if (!arguments->IsEmpty() && Services::AppHost::Current().Settings().SetupDone())
		{
			ShowChat(arguments);
		}
		Window::Current->Activate();
		return;
	}
	// The first activation of the process, before its first page.
	ApplyLaunchTheme();
	if (chat->IsEmpty())
	{
		chat = arguments;
	}

	// The window's dispatcher exists from here on: the services start now, and
	// the core opens off the UI thread (AppHost::Start). The UI never waits for it.
	Services::AppHost::Start(Window::Current->Dispatcher);
	Services::LogExport::Run();
	// An incoming call (or one just placed) brings the call screen up over
	// whatever page is open, once (voip plan V2).
	Services::AppHost::Current().Calls().SetShowScreen([]()
	{
		// A layer over the page on screen, which dims and recedes (CallScreenPage).
		Pages::CallScreenPage::Show();
	});

	rootFrame = ref new Frame();
	// generic.xaml's template with the layers over the pages (Controls/Overlay).
	rootFrame->Style = safe_cast<Windows::UI::Xaml::Style^>(Resources->Lookup(L"SupFrameStyle"));
	// 8.1's Segoe WP from the package for all text that names no font (App.xaml).
	rootFrame->FontFamily = ref new Windows::UI::Xaml::Media::FontFamily("ms-appx:///Assets/Fonts/SegoeWP.ttc#Segoe WP");
	// Pages keep their place as app bars and the status bar come and go. The
	// wizard and the media viewer hide the status bar; the main page's Pivot,
	// and the media list's and the new group's, keeps its room itself.
	Controls::BarRoom::Watch(rootFrame, [](Page^ page)
	{
		return dynamic_cast<Pages::SetupPage^>(page) != nullptr || dynamic_cast<Pages::MainPage^>(page) != nullptr
			|| dynamic_cast<Pages::MediaListPage^>(page) != nullptr
			|| dynamic_cast<Pages::NewGroupPage^>(page) != nullptr
			|| dynamic_cast<Pages::ChatMediaPage^>(page) != nullptr
			|| dynamic_cast<Pages::CallScreenPage^>(page) != nullptr;  // the noise under the status bar (M5)
	});
	SuspensionManager::RegisterFrame(rootFrame, "AppFrame");
	Views::InAppBanner::Watch(rootFrame);
	Controls::Overlay::Watch(rootFrame);
	rootFrame->CacheSize = 1;

	auto prerequisite = task<void>([](){});
	if (e->PreviousExecutionState == ApplicationExecutionState::Terminated)
	{
		prerequisite = SuspensionManager::RestoreAsync();
	}

	prerequisite.then([=](task<void> restored)
	{
		try
		{
			restored.get();
		}
		catch (Exception^)
		{
			// No usable saved state: start from the first page.
		}

		if (rootFrame->Content == nullptr)
		{
			// Signed in through the wizard before: the main page; else the wizard.
			// The frame's own transition, as the system plays it for a first page.
			const bool setupDone = Services::AppHost::Current().Settings().SetupDone();
			TypeName first = setupDone ? Pages::MainPage::typeid : Pages::SetupPage::typeid;
			if (!rootFrame->Navigate(first, arguments))
			{
				throw ref new FailureException("Failed to create initial page");
			}
		}
		// Back from a picker after the system closed the app: its chat over the
		// main page, unless the restored stack already ends in a chat.
		if (!chat->IsEmpty() && Services::AppHost::Current().Settings().SetupDone()
			&& dynamic_cast<Pages::ChatPage^>(rootFrame->Content) == nullptr)
		{
			rootFrame->Navigate(Pages::ChatPage::typeid, chat);
		}

		Window::Current->Content = rootFrame;
		Window::Current->Activate();
	}, task_continuation_context::use_current());
}

void App::OnSuspending(Object^ sender, SuspendingEventArgs^ e)
{
	(void) sender;

	Views::InAppBanner::Dismiss();
	Services::AppHost::Current().Suspend();

	auto deferral = e->SuspendingOperation->GetDeferral();
	SuspensionManager::SaveAsync().then([=](task<void> saved)
	{
		try
		{
			saved.get();
		}
		catch (Exception^)
		{
		}
		deferral->Complete();
	});
}

void App::OnResuming(Object^ sender, Object^ e)
{
	(void) sender;
	(void) e;
	Services::AppHost::Current().Resume();
}

void App::ShowSetup()
{
	auto rootFrame = dynamic_cast<Frame^>(Window::Current->Content);
	if (rootFrame == nullptr)
	{
		return;
	}
	rootFrame->Navigate(Pages::SetupPage::typeid);
	rootFrame->BackStack->Clear();
}

void App::ShowChat(String^ jid)
{
	auto rootFrame = dynamic_cast<Frame^>(Window::Current->Content);
	if (rootFrame == nullptr || !rootFrame->Navigate(Pages::ChatPage::typeid, jid))
	{
		return;
	}
	// Everything after the main page goes (the picker, the chat it came from).
	auto stack = rootFrame->BackStack;
	unsigned keep = 0;
	while (keep < stack->Size && stack->GetAt(keep)->SourcePageType.Name != Pages::MainPage::typeid->FullName)
	{
		++keep;
	}
	keep = keep < stack->Size ? keep + 1 : 0;
	while (stack->Size > keep)
	{
		stack->RemoveAt(stack->Size - 1);
	}
}

void App::ShowMain(bool fromSetup)
{
	auto rootFrame = dynamic_cast<Frame^>(Window::Current->Content);
	if (rootFrame == nullptr)
	{
		return;
	}
	// From the wizard: no turnstile - the title stays where the wizard left it
	// and the main page's own takes its place (SetupPage::Finish).
	if (fromSetup)
	{
		rootFrame->Navigate(Pages::MainPage::typeid, L"setup", ref new Controls::QuietTransitionInfo());
	}
	else
	{
		rootFrame->Navigate(Pages::MainPage::typeid, L"");
	}
	rootFrame->BackStack->Clear();
}
