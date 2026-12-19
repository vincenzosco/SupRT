//
// ChatMediaPage.xaml.cpp
//

#include "pch.h"
#include "Pages\ChatMediaPage.xaml.h"
#include "App.xaml.h"
#include "Controls\Messages\MessageMedia.h"
#include "Controls\Motion.h"
#include "Data\phonematch.h"
#include "Data\utf.h"
#include "Data\viewerclose.h"
#include "Services\AppHost.h"
#include "Services\UiScheduler.h"
#include "Services\Forwarding.h"
#include "Services\MediaActions.h"
#include "Controls\BarRoom.h"
#include "Controls\Overlay.h"
#include "Controls\QuietTransitionInfo.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cwchar>
#include <memory>

using namespace Sup::Pages;
using namespace Sup::Services;
using namespace Sup::ViewModels;

using namespace Platform;
using namespace Windows::Foundation;
using namespace Windows::Phone::UI::Input;
using namespace Windows::UI::ViewManagement;
using namespace Windows::UI::Xaml;
using namespace Windows::UI::Xaml::Controls;
using namespace Windows::UI::Xaml::Data;
using namespace Windows::UI::Xaml::Input;
using namespace Windows::UI::Xaml::Media;
using namespace Windows::UI::Xaml::Media::Animation;
using namespace Windows::UI::Xaml::Navigation;

namespace
{
	// The flight as Windows 10's ConnectedAnimation (research 2026-12-08 §14.4):
	// out 300 ms on (0.8, 0)(0.2, 1), back 200 ms on (0.1, 0.9)(0.2, 1).
	const double kGrow = 0.3;
	const double kHome = 0.2;
	const Point kGrowC1(0.8f, 0), kGrowC2(0.2f, 1);
	const Point kHomeC1(0.1f, 0.9f), kHomeC2(0.2f, 1);
	const double kCrossfade = 0.15;   // the thumbnail into the full picture at landing
	const double kFade = 0.25;

	String^ Str(const std::string &s)
	{
		const std::wstring w = sup::data::utf16(s);
		return ref new String(w.c_str(), static_cast<unsigned>(w.size()));
	}

	String^ Num(size_t n)
	{
		return ref new String(std::to_wstring(n).c_str());
	}

	Windows::UI::Xaml::Visibility Shown(bool on)
	{
		return on ? Windows::UI::Xaml::Visibility::Visible : Windows::UI::Xaml::Visibility::Collapsed;
	}

	// The screen's width in raw pixels.
	int ScreenPixels()
	{
		return static_cast<int>(Window::Current->Bounds.Width *
			Windows::Graphics::Display::DisplayInformation::GetForCurrentView()->RawPixelsPerViewPixel);
	}

	// How wide to decode the picture shown, for its zoom: 4x the screen's if the
	// phone has room for it twice over (a decode needs more than the bitmap),
	// else 2x. Too wide a decode is not an error one can catch: a 6x one crashed
	// Windows.UI.Xaml with an access violation and no Sup frame in the stack.
	int DecodeWidth(double aspect)
	{
		const int screen = ScreenPixels();
		const double bitmap = 4.0 * screen * (4.0 * screen / (aspect > 0 ? aspect : 1.0)) * 4;  // bytes
		const unsigned long long limit = Windows::System::MemoryManager::AppMemoryUsageLimit;
		const unsigned long long used = Windows::System::MemoryManager::AppMemoryUsage;
		const double free = limit > used ? static_cast<double>(limit - used) : 0;
		return free >= 3 * bitmap ? 4 * screen : 2 * screen;
	}

	void SetStatusBar(bool shown)
	{
		StatusBar^ bar = StatusBar::GetForCurrentView();
		concurrency::create_task(shown ? bar->ShowAsync() : bar->HideAsync()).then([](concurrency::task<void> t)
		{
			try
			{
				t.get();
			}
			catch (Exception^)
			{
			}
		});
	}

	Rect InWindow(FrameworkElement^ e)
	{
		return e->TransformToVisual(nullptr)->TransformBounds(Rect(0, 0, static_cast<float>(e->ActualWidth),
			static_cast<float>(e->ActualHeight)));
	}

	// The first Image that shows a picture in a thumbnail's tree (a bubble's
	// picture, a mosaic's tile, a grid cell's template), for its source. Not
	// just the first: a MediaCell's is its "no preview yet" icon, collapsed
	// under the photo - and that white icon was what grew to the screen.
	Image^ ImageIn(DependencyObject^ e)
	{
		if (auto image = dynamic_cast<Image^>(e))
		{
			// Nor a picture from the package: the icon is all a cell without a preview shows.
			auto bitmap = dynamic_cast<Windows::UI::Xaml::Media::Imaging::BitmapImage^>(image->Source);
			const bool package = bitmap != nullptr && bitmap->UriSource != nullptr && bitmap->UriSource->SchemeName == L"ms-appx";
			return image->Source != nullptr && !package && image->Visibility == Windows::UI::Xaml::Visibility::Visible
				? image : nullptr;
		}
		auto element = dynamic_cast<UIElement^>(e);
		if (element != nullptr && element->Visibility != Windows::UI::Xaml::Visibility::Visible)
		{
			return nullptr;  // a video's veil while it is no video, and the like
		}
		const int n = VisualTreeHelper::GetChildrenCount(e);
		for (int i = 0; i < n; ++i)
		{
			if (Image^ found = ImageIn(VisualTreeHelper::GetChild(e, i)))
			{
				return found;
			}
		}
		return nullptr;
	}

	// Where the next viewer grows from (Morph); UI thread only.
	struct MorphFrom
	{
		bool armed;
		Rect rect;          // the thumbnail, in the window
		ImageSource^ preview;
		WeakReference source;  // the thumbnail itself
	};
	MorphFrom g_from = { false };

	// A viewer left by "forward" is made anew on Back from the picker (its
	// cache is off): what it showed and its way home.
	struct Resume
	{
		bool armed;
		std::string jid;
		int64_t id;
		bool morphed;
		int64_t fromId;
		WeakReference source;
		Rect from;
	};
	Resume g_resume = { false };

	// One info for every navigation here, alive for the process: with a new one
	// each time, the viewer opened again after Back crashed in Windows.UI.Xaml
	// reading freed memory (0xDDDDDDDD) - the frame dropping the forward entry's
	// info, a class of ours derived from its own, while it still used it.
	Sup::Controls::QuietTransitionInfo^ g_quiet;

	// Where a picture of this aspect stands in w x h (Stretch Uniform).
	Rect FitIn(double w, double h, double aspect)
	{
		double fw = w, fh = aspect > 0 ? w / aspect : w;
		if (fh > h)
		{
			fh = h;
			fw = aspect > 0 ? h * aspect : h;
		}
		return Rect(static_cast<float>((w - fw) / 2), static_cast<float>((h - fh) / 2), static_cast<float>(fw),
			static_cast<float>(fh));
	}

	double AspectOfSource(ImageSource^ source, const Rect &fallback)
	{
		auto bitmap = dynamic_cast<Windows::UI::Xaml::Media::Imaging::BitmapSource^>(source);
		if (bitmap != nullptr && bitmap->PixelWidth > 0 && bitmap->PixelHeight > 0)
		{
			return static_cast<double>(bitmap->PixelWidth) / bitmap->PixelHeight;
		}
		return fallback.Height > 0 ? fallback.Width / fallback.Height : 1;
	}

	// The picture flying between a thumbnail and the viewer page (the header):
	// the black and the picture in Overlay's panel over the pages - at the
	// window's origin, so window coordinates - across the quiet navigation
	// either way. One at a time. UI thread only.
	struct Flight
	{
		Grid^ host;
		Windows::UI::Xaml::Shapes::Rectangle^ shade;
		Image^ flier;
		CompositeTransform^ move;
		WeakReference source;  // the thumbnail, hidden while the picture is out of it
		Storyboard^ board;     // the flight or the fade under way
		WeakReference barPage; // the page under whose app bar is hidden while it flies
		unsigned run;          // which board is the flight's: a new one or a stop moves it on
		bool hooked;           // the frame's Navigating is watched
	};
	Flight g_flight;

	Frame^ TheFrame()
	{
		return dynamic_cast<Frame^>(Window::Current->Content);
	}

	// A page's Back while the picture moves (the chat's, under it going out or
	// coming home) is held: the frame would go on under a picture in flight.
	void HoldBack(Frame^ frame)
	{
		if (g_flight.hooked)
		{
			return;
		}
		g_flight.hooked = true;
		frame->Navigating += ref new NavigatingCancelEventHandler([](Object^, NavigatingCancelEventArgs^ e)
		{
			if (g_flight.board != nullptr && e->NavigationMode == NavigationMode::Back)
			{
				e->Cancel = true;
			}
		});
	}

	// The page under's app bar is the phone's, over everything: it stood over
	// the black (the info page's). Hidden, not replaced (a replaced
	// Page.BottomAppBar hides for good on WP8.1), and BarRoom keeps the page's
	// room as it was, so nothing moves.
	void HideBar(Page^ page)
	{
		auto bar = page != nullptr ? dynamic_cast<CommandBar^>(page->BottomAppBar) : nullptr;
		if (bar != nullptr && bar->Visibility == Windows::UI::Xaml::Visibility::Visible)
		{
			bar->Visibility = Windows::UI::Xaml::Visibility::Collapsed;
			g_flight.barPage = WeakReference(page);
		}
	}

	void ShowBar()
	{
		auto page = g_flight.barPage.Resolve<Page>();
		g_flight.barPage = WeakReference();
		if (auto bar = page != nullptr ? dynamic_cast<CommandBar^>(page->BottomAppBar) : nullptr)
		{
			bar->Visibility = Windows::UI::Xaml::Visibility::Visible;
			Sup::Controls::BarRoom::Refit(page);  // kept room: no change; a bar new to the page: its room now
		}
	}

	bool OpenFlight()
	{
		Panel^ panel = Sup::Controls::Overlay::Host();
		if (panel == nullptr)
		{
			return false;
		}
		if (g_flight.host == nullptr)
		{
			g_flight.host = ref new Grid();
			g_flight.shade = ref new Windows::UI::Xaml::Shapes::Rectangle();
			g_flight.shade->Fill = ref new SolidColorBrush(Windows::UI::Colors::Black);
			g_flight.shade->Opacity = 0;
			auto canvas = ref new Canvas();
			canvas->IsHitTestVisible = false;
			g_flight.flier = ref new Image();
			g_flight.flier->Stretch = Stretch::Fill;
			g_flight.flier->RenderTransformOrigin = Point(0, 0);
			g_flight.move = ref new CompositeTransform();
			g_flight.flier->RenderTransform = g_flight.move;
			canvas->Children->Append(g_flight.flier);
			g_flight.host->Children->Append(g_flight.shade);
			g_flight.host->Children->Append(canvas);
			panel->Children->Append(g_flight.host);  // takes the taps meanwhile
		}
		return true;
	}

	void CloseFlight()
	{
		Storyboard^ board = g_flight.board;
		g_flight.board = nullptr;
		++g_flight.run;  // its Completed, should it still come, is no one's
		if (board != nullptr)
		{
			board->Stop();
		}
		if (auto source = g_flight.source.Resolve<FrameworkElement>())
		{
			source->Opacity = 1;
		}
		g_flight.source = WeakReference();
		ShowBar();
		if (g_flight.host != nullptr)
		{
			if (Panel^ panel = Sup::Controls::Overlay::Host())
			{
				unsigned index = 0;
				if (panel->Children->IndexOf(g_flight.host, &index))
				{
					panel->Children->RemoveAt(index);
				}
			}
			g_flight.host = nullptr;
			g_flight.shade = nullptr;
			g_flight.flier = nullptr;
			g_flight.move = nullptr;
		}
	}

	// The flier at fit (window), and its transform and its clip's at the
	// thumbnail (from): the thumbnail's rect covered - a square cell of a wide
	// photo shows its middle - and cropped to it.
	void PlaceFlier(const Rect &fit, const Rect &from, double &scale, double &x, double &y, double &clipX, double &clipY)
	{
		Image^ flier = g_flight.flier;
		Canvas::SetLeft(flier, fit.X);
		Canvas::SetTop(flier, fit.Y);
		flier->Width = fit.Width;
		flier->Height = fit.Height;
		scale = (std::max)(from.Width / fit.Width, from.Height / fit.Height);
		x = from.X + from.Width / 2 - fit.X - fit.Width * scale / 2;
		y = from.Y + from.Height / 2 - fit.Y - fit.Height * scale / 2;
		clipX = scale > 0 ? (std::min)(1.0, from.Width / scale / fit.Width) : 1;
		clipY = scale > 0 ? (std::min)(1.0, from.Height / scale / fit.Height) : 1;
		auto clip = ref new RectangleGeometry();
		clip->Rect = Rect(0, 0, fit.Width, fit.Height);
		auto crop = ref new CompositeTransform();
		crop->CenterX = fit.Width / 2;
		crop->CenterY = fit.Height / 2;
		clip->Transform = crop;
		flier->Clip = clip;
	}

	// The flier's crop (PlaceFlier's clip) from one scale to another, along
	// with the flight. Dependent allowed: if 8.1 does not take a clip's
	// transform off the UI thread (probe P4), it still runs.
	void AddCrop(Storyboard^ board, Image^ flier, double fromX, double fromY, double toX, double toY, double seconds,
		Point c1, Point c2)
	{
		auto clip = dynamic_cast<RectangleGeometry^>(flier->Clip);
		auto crop = clip != nullptr ? dynamic_cast<CompositeTransform^>(clip->Transform) : nullptr;
		if (crop == nullptr)
		{
			return;
		}
		crop->ScaleX = toX;  // end values first, the board holds the start (probes D3, D4)
		crop->ScaleY = toY;
		Sup::Controls::Motion::AddCurve(board, crop, L"ScaleX", fromX, toX, 0, seconds, c1, c2);
		safe_cast<DoubleAnimationUsingKeyFrames^>(board->Children->GetAt(board->Children->Size - 1))->EnableDependentAnimation = true;
		Sup::Controls::Motion::AddCurve(board, crop, L"ScaleY", fromY, toY, 0, seconds, c1, c2);
		safe_cast<DoubleAnimationUsingKeyFrames^>(board->Children->GetAt(board->Children->Size - 1))->EnableDependentAnimation = true;
	}

	// The board is the flight's; at its end, done (unless another took over).
	// Told by a count, not by the sender: a Storyboard^ and the Object^ sender
	// are two interfaces of one object, never equal as handles - the flight
	// never ended, its black held the screen and every Back (2026-12-08).
	void RunFlight(Storyboard^ board, std::function<void()> done)
	{
		g_flight.board = board;
		const unsigned run = ++g_flight.run;
		board->Completed += ref new EventHandler<Object^>([done, run](Object^, Object^)
		{
			if (g_flight.run != run)
			{
				return;  // stopped: whoever stopped it has the flight now
			}
			g_flight.board = nullptr;
			done();
		});
		board->Begin();
	}

	// The page back is laid out: the picture (at fit, the finger's s / sx / sy
	// on it) into its thumbnail where that stands now, if it is on screen;
	// otherwise it fades out with the black. Then the flight is over.
	void FlyHome(Rect fit, double s, double sx, double sy)
	{
		if (g_flight.host == nullptr)
		{
			return;
		}
		auto source = g_flight.source.Resolve<FrameworkElement>();
		const Rect window = Window::Current->Bounds;
		Rect from;
		bool home = source != nullptr && source->ActualWidth > 0 &&
			g_flight.flier->Visibility == Windows::UI::Xaml::Visibility::Visible;
		if (home)
		{
			from = InWindow(source);
			home = from.Y + from.Height > 0 && from.Y < window.Height && from.X + from.Width > 0 && from.X < window.Width;
		}
		auto board = ref new Storyboard();
		const double shade = g_flight.shade->Opacity;
		g_flight.shade->Opacity = 0;
		if (home)
		{
			double scale, x, y, clipX, clipY;
			PlaceFlier(fit, from, scale, x, y, clipX, clipY);
			CompositeTransform^ move = g_flight.move;
			move->ScaleX = scale;
			move->ScaleY = scale;
			move->TranslateX = x;
			move->TranslateY = y;
			Sup::Controls::Motion::AddCurve(board, move, L"ScaleX", s, scale, 0, kHome, kHomeC1, kHomeC2);
			Sup::Controls::Motion::AddCurve(board, move, L"ScaleY", s, scale, 0, kHome, kHomeC1, kHomeC2);
			Sup::Controls::Motion::AddCurve(board, move, L"TranslateX", sx, x, 0, kHome, kHomeC1, kHomeC2);
			Sup::Controls::Motion::AddCurve(board, move, L"TranslateY", sy, y, 0, kHome, kHomeC1, kHomeC2);
			AddCrop(board, g_flight.flier, 1, 1, clipX, clipY, kHome, kHomeC1, kHomeC2);
			Sup::Controls::Motion::AddFade(board, g_flight.shade, shade, 0, 0, kHome);
		}
		else
		{
			if (source != nullptr)
			{
				source->Opacity = 1;
			}
			g_flight.host->Opacity = 0;
			Sup::Controls::Motion::AddFade(board, g_flight.host, 1, 0, 0, kFade);
			g_flight.shade->Opacity = shade;
		}
		RunFlight(board, []() { CloseFlight(); });  // the thumbnail shown again: the picture landed on it
	}
}

namespace
{
	// ViewerFlow's ports: the page's, through a weak reference (the page owns the machine).
	struct ViewerPortsImpl : sup::data::ViewerPorts
	{
		WeakReference page;
		explicit ViewerPortsImpl(ChatMediaPage^ p) : page(p) {}
		virtual void chrome(bool shown) override { if (ChatMediaPage^ p = page.Resolve<ChatMediaPage>()) p->ShowChrome(shown); }
		virtual void landed() override { if (ChatMediaPage^ p = page.Resolve<ChatMediaPage>()) p->Landed(); }
		virtual void leave() override { if (ChatMediaPage^ p = page.Resolve<ChatMediaPage>()) p->GoAway(); }
	};
}

ChatMediaPage::ChatMediaPage()
	: _currentId(0), _building(false), _at(-1), _modelSubscription(0), _thumbSubscription(0), _chrome(true),
	_zooming(false), _captured(false), _lastX(0), _lastY(0), _lastSpread(0), _swipeX(0), _speed(0), _lastTime(0),
	_fromId(0), _morphed(false), _story(false)
{
	InitializeComponent();
	NavigationCacheMode = Navigation::NavigationCacheMode::Disabled;  // one viewer at a time, made anew
	WeakReference weak(this);
	// The bar's menu is open: the chrome stays under it (Linger reads IsOpen).
	Bar->Opened += ref new EventHandler<Object^>([weak](Object^, Object^)
	{
		if (ChatMediaPage^ self = weak.Resolve<ChatMediaPage>())
		{
			self->Linger();
		}
	});
	Bar->Closed += ref new EventHandler<Object^>([weak](Object^, Object^)
	{
		if (ChatMediaPage^ self = weak.Resolve<ChatMediaPage>())
		{
			self->Linger();
		}
	});
	// The page that comes by the frame's transition shows its bar once it is
	// there: after the frame's Navigated, where Controls/BarRoom looks.
	Loaded += ref new RoutedEventHandler([weak](Object^, RoutedEventArgs^)
	{
		ChatMediaPage^ self = weak.Resolve<ChatMediaPage>();
		if (self != nullptr && self->_viewer)
		{
			self->_viewer->arrived();  // a flight's landing shows it itself
		}
	});
}

void ChatMediaPage::Morph(FrameworkElement^ from)
{
	Image^ image = from != nullptr ? ImageIn(from) : nullptr;
	if (image == nullptr || image->Source == nullptr || from->ActualWidth <= 0)
	{
		return;  // nothing to grow: the page comes as it always did
	}
	g_from.armed = true;
	g_from.rect = InWindow(from);
	g_from.preview = image->Source;
	g_from.source = WeakReference(from);
}

bool ChatMediaPage::KeepsBar(Page^ page)
{
	if (g_flight.host == nullptr)
	{
		return false;
	}
	g_flight.barPage = WeakReference(page);
	return true;
}

void ChatMediaPage::Show(String^ jid, int64_t msgId)
{
	Windows::UI::Xaml::Controls::Frame^ frame = TheFrame();
	const bool morph = g_from.armed;
	g_from.armed = false;
	if (frame == nullptr)
	{
		return;
	}
	String^ parameter = jid + L"|" + msgId.ToString();
	if (!morph || g_flight.host != nullptr || !OpenFlight())
	{
		g_from.preview = nullptr;
		g_from.source = WeakReference();
		frame->Navigate(ChatMediaPage::typeid, parameter);  // the frame's own transition, both ways
		return;
	}
	// The picture grows over the live page from its thumbnail to where the
	// page will show it: the page has no status bar (ownTop) and comes without
	// its bar, so its room is the window less the navigation bar's.
	HoldBack(frame);
	SetStatusBar(false);
	HideBar(dynamic_cast<Page^>(frame->Content));
	const Rect window = Window::Current->Bounds;
	const Rect fit = FitIn(window.Width, window.Height - Sup::Controls::BarRoom::Nav(),
		AspectOfSource(g_from.preview, g_from.rect));
	g_flight.flier->Source = g_from.preview;
	g_flight.flier->Visibility = Windows::UI::Xaml::Visibility::Visible;
	g_from.preview = nullptr;
	g_flight.source = g_from.source;
	g_from.source = WeakReference();
	double scale, x, y, clipX, clipY;
	PlaceFlier(fit, g_from.rect, scale, x, y, clipX, clipY);
	if (auto source = g_flight.source.Resolve<FrameworkElement>())
	{
		source->Opacity = 0;  // one picture, the flier: not the thumbnail too under the thin black
	}
	CompositeTransform^ move = g_flight.move;
	move->ScaleX = 1;  // end values first, the board holds the start (probes D3, D4)
	move->ScaleY = 1;
	move->TranslateX = 0;
	move->TranslateY = 0;
	g_flight.shade->Opacity = 1;
	auto board = ref new Storyboard();
	Sup::Controls::Motion::AddCurve(board, move, L"ScaleX", scale, 1, 0, kGrow, kGrowC1, kGrowC2);
	Sup::Controls::Motion::AddCurve(board, move, L"ScaleY", scale, 1, 0, kGrow, kGrowC1, kGrowC2);
	Sup::Controls::Motion::AddCurve(board, move, L"TranslateX", x, 0, 0, kGrow, kGrowC1, kGrowC2);
	Sup::Controls::Motion::AddCurve(board, move, L"TranslateY", y, 0, 0, kGrow, kGrowC1, kGrowC2);
	AddCrop(board, g_flight.flier, clipX, clipY, 1, 1, kGrow, kGrowC1, kGrowC2);
	Sup::Controls::Motion::AddFade(board, g_flight.shade, 0, 1, 0, kGrow);
	const Rect from = g_from.rect;
	RunFlight(board, [parameter, from]()
	{
		// Under the opaque black: the page comes quietly, the picture waits over
		// it for the page's own (Landed). Should the frame not go, nothing waits.
		if (auto source = g_flight.source.Resolve<FrameworkElement>())
		{
			source->Opacity = 1;
		}
		ShowBar();  // the page goes in this same tick: its bar is back for its return
		Windows::UI::Xaml::Controls::Frame^ frame = TheFrame();
		if (frame == nullptr || !frame->Navigate(ChatMediaPage::typeid, parameter,
			g_quiet != nullptr ? g_quiet : (g_quiet = ref new Sup::Controls::QuietTransitionInfo())))
		{
			CloseFlight();
			SetStatusBar(true);
		}
	});
}

void ChatMediaPage::OnNavigatedTo(NavigationEventArgs^ e)
{
	Page::OnNavigatedTo(e);
	String^ parameter = dynamic_cast<String^>(e->Parameter);
	const std::wstring p = parameter != nullptr ? std::wstring(parameter->Data(), parameter->Length()) : std::wstring();
	const size_t bar = p.rfind(L'|');
	if (bar != std::wstring::npos)
	{
		_jid = sup::data::utf8(p.c_str(), static_cast<unsigned>(bar));
		_currentId = _wtoi64(p.c_str() + bar + 1);
	}
	bool landing = false;
	if (e->NavigationMode == NavigationMode::New && g_flight.host != nullptr && g_flight.board == nullptr)
	{
		// The flight landed: it waits over this page for its picture (Landed).
		_morphed = true;
		landing = true;
		_fromId = _currentId;
		_source = g_flight.source;
		_from = InWindow(g_flight.flier);
		Flip->Opacity = 0;
		Overlay->Opacity = 0;
		TopMove->Y = -200;  // off the top until the chrome comes (ShowChrome)
	}
	else if (e->NavigationMode == NavigationMode::Back && g_resume.armed && g_resume.jid == _jid)
	{
		// Back from the forward's picker: the picture it showed, and its way home.
		_currentId = g_resume.id;
		_morphed = g_resume.morphed;
		_fromId = g_resume.fromId;
		_source = g_resume.source;
		_from = g_resume.from;
	}
	g_resume.armed = false;
	g_resume.source = WeakReference();
	_viewerPorts = std::make_shared<ViewerPortsImpl>(this);
	_viewer = std::make_shared<sup::data::ViewerFlow>(*_viewerPorts, landing);
	_viewer->setScheduler(UiScheduler());
	_viewer->setTrace([](const std::string &line) { OutputDebugStringA(("hsm viewer: " + line + "\n").c_str()); });
	_viewer->start();
	_story = _jid == "status@broadcast";
	SetStatusBar(false);
	AppHost &app = AppHost::Current();
	SaveButton->Label = app.Localizer().GetLower(L"Save");
	ForwardButton->Label = app.Localizer().GetLower(L"Forward");
	ShareButton->Label = app.Localizer().GetLower(L"ShareTitle");
	DeleteButton->Label = app.Localizer().GetLower(L"Delete");
	// The caption over the bar: the bar's height as the phone told it (57.6
	// until it has - 72 x 0.8, every 8.1 phone's).
	const double barHeight = app.Settings().BarHeight() > 0 ? app.Settings().BarHeight() : 57.6;
	Caption->Margin = Thickness(19.2, 41.6, 19.2, 19.2 + barHeight);
	WeakReference weak(this);
	_backToken = HardwareButtons::BackPressed += ref new EventHandler<BackPressedEventArgs^>([weak](Object^, BackPressedEventArgs^ args)
	{
		ChatMediaPage^ self = weak.Resolve<ChatMediaPage>();
		if (self != nullptr && self->Frame != nullptr && self->Frame->CanGoBack)
		{
			args->Handled = true;
			self->Leave();
		}
	});
	AppHost &host = AppHost::Current();
	// The core's preview for a page shown or next to it, as it comes (the
	// model hears it too, for the pages that come near later).
	_thumbSubscription = host.Client().SubscribeThumb([weak](int64_t id, const std::string &jpeg)
	{
		ChatMediaPage^ self = weak.Resolve<ChatMediaPage>();
		if (self == nullptr)
		{
			return;
		}
		const int at = self->_at;
		for (size_t i = 0; i < self->_slots.size(); ++i)
		{
			MediaSlot &slot = self->_slots[i];
			if (slot.id == id && slot.asked < 1 && std::abs(static_cast<int>(i) - at) <= 1)
			{
				slot.asked = 1;
				Sup::Controls::DecodeJpeg(jpeg, ScreenPixels(), self->Shower(id, 1));
			}
		}
	});
	_model.reset(new MediaModel(host.Client(), host.Reader(), host.Format(), host.Localizer()));
	_modelSubscription = _model->Subscribe([weak]()
	{
		if (ChatMediaPage^ self = weak.Resolve<ChatMediaPage>())
		{
			self->Sync();
		}
	});
	_model->Open(_jid, true);
}

void ChatMediaPage::OnNavigatedFrom(NavigationEventArgs^ e)
{
	Page::OnNavigatedFrom(e);
	if (e->NavigationMode == NavigationMode::New && !Leaving())
	{
		// On to another page (forward's picker): Back from there makes the page anew.
		g_resume.armed = true;
		g_resume.jid = _jid;
		g_resume.id = _currentId;
		g_resume.morphed = _morphed;
		g_resume.fromId = _fromId;
		g_resume.source = _source;
		g_resume.from = _from;
	}
	if (_viewer && _viewer->landing())
	{
		CloseFlight();  // gone before its picture came: nothing to fade over
	}
	HardwareButtons::BackPressed -= _backToken;
	StopFill();
	Listen(nullptr);
	AppHost::Current().Client().UnsubscribeThumb(_thumbSubscription);
	_thumbSubscription = 0;
	if (_model)
	{
		// Closed, not freed: this may run inside its own notification.
		_model->Unsubscribe(_modelSubscription);
		_model->Close();
	}
	// The pages we go to do not all set the status bar themselves.
	SetStatusBar(true);
}

MediaItem^ ChatMediaPage::Current()
{
	return _model ? _model->Find(_currentId) : nullptr;
}

void ChatMediaPage::Sync()
{
	if (!_model->Loaded())
	{
		return;
	}
	auto items = _model->Items();
	bool same = items->Size == _slots.size();
	for (unsigned i = 0; same && i < items->Size; ++i)
	{
		same = safe_cast<MediaItem^>(items->GetAt(i))->Id() == _slots[i].id;
	}
	if (!same)
	{
		if (items->Size == 0)
		{
			// Nothing (left) to show. Later: the model is inside its notification.
			WeakReference weak(this);
			Dispatcher->RunAsync(Windows::UI::Core::CoreDispatcherPriority::Normal,
				ref new Windows::UI::Core::DispatchedHandler([weak]()
			{
				if (ChatMediaPage^ self = weak.Resolve<ChatMediaPage>())
				{
					self->Leave();
				}
			}));
			return;
		}
		// The one shown stays by its id; deleted - the one that took its place.
		// shortcut: a message older than the model's last 150 media opens at the
		// newest one; upgrade when readChatMedia can read around a message.
		int at = _model->IndexOf(_currentId);
		if (at < 0)
		{
			const int last = static_cast<int>(items->Size) - 1;
			at = _at < 0 ? last : (std::min)(_at, last);
		}
		_building = true;
		Flip->Children->Clear();
		_slots.clear();
		for (unsigned i = 0; i < items->Size; ++i)
		{
			MediaSlot slot;
			slot.id = safe_cast<MediaItem^>(items->GetAt(i))->Id();
			slot.asked = slot.shown = 0;
			slot.image = ref new Image();
			slot.image->Width = Flip->ActualWidth;
			slot.image->Height = Flip->ActualHeight;
			slot.zoom = ref new Grid();
			slot.zoom->Children->Append(slot.image);
			// Transparent, not empty: the black bars beside the picture take touches too.
			slot.frame = ref new Grid();
			slot.frame->Background = ref new Windows::UI::Xaml::Media::SolidColorBrush(Windows::UI::Colors::Transparent);
			slot.frame->Children->Append(slot.zoom);
			Hook(slot);
			slot.frame->Visibility = Windows::UI::Xaml::Visibility::Collapsed;
			Flip->Children->Append(slot.frame);
			_slots.push_back(slot);
		}
		_building = false;
		GoTo(at);
		return;
	}
	Select();
}

void ChatMediaPage::Select()
{
	const int at = _at;
	if (_building || at < 0 || at >= static_cast<int>(_slots.size()))
	{
		return;
	}
	for (size_t i = 0; i < _slots.size(); ++i)
	{
		MediaSlot &slot = _slots[i];
		if (slot.id == _currentId && static_cast<int>(i) != at)
		{
			ResetZoom(slot);  // left: unzoomed when one comes back
		}
		if (std::abs(static_cast<int>(i) - at) > 1 && slot.asked != 0)
		{
			slot.image->Source = nullptr;
			slot.asked = slot.shown = 0;
		}
	}
	_currentId = _slots[at].id;
	for (int i = (std::max)(0, at - 1); i <= at + 1 && i < static_cast<int>(_slots.size()); ++i)
	{
		Load(static_cast<size_t>(i), 1);
	}
	Load(static_cast<size_t>(at), 2);
	Listen(Current());
	ShowInfo();
	if (_story)
	{
		ShowSegments();
	}
}

namespace
{
	const double kStorySeconds = 5;  // a status shown, as WhatsApp's photos

	// Whose a status is: ours, or its author's.
	std::string Author(Sup::ViewModels::MediaItem^ item)
	{
		return item == nullptr ? std::string() : item->Row().fromMe ? std::string("me") : item->Row().senderJid;
	}
}

void ChatMediaPage::StopFill()
{
	if (_fill != nullptr)
	{
		_fill->Stop();
		_fill = nullptr;
	}
}

void ChatMediaPage::ShowSegments()
{
	StopFill();
	Segments->Children->Clear();
	Segments->ColumnDefinitions->Clear();
	_run.clear();
	const int at = _at;
	if (at < 0 || at >= static_cast<int>(_slots.size()) || !_model || Leaving())
	{
		Segments->Visibility = Windows::UI::Xaml::Visibility::Collapsed;
		return;
	}
	const std::string who = Author(_model->Find(_slots[at].id));
	size_t mine = 0;
	for (size_t i = 0; i < _slots.size(); ++i)
	{
		if (Author(_model->Find(_slots[i].id)) == who)
		{
			if (static_cast<int>(i) == at)
			{
				mine = _run.size();
			}
			_run.push_back(i);
		}
	}
	auto dim = ref new SolidColorBrush(Windows::UI::ColorHelper::FromArgb(0x66, 0xFF, 0xFF, 0xFF));
	auto white = ref new SolidColorBrush(Windows::UI::Colors::White);
	for (size_t k = 0; k < _run.size(); ++k)
	{
		auto column = ref new ColumnDefinition();
		column->Width = GridLength(1, GridUnitType::Star);
		Segments->ColumnDefinitions->Append(column);
		auto back = ref new Windows::UI::Xaml::Shapes::Rectangle();
		back->Height = 2.5;
		back->Fill = dim;
		auto bar = ref new Windows::UI::Xaml::Shapes::Rectangle();
		bar->Height = 2.5;
		bar->Fill = white;
		auto scale = ref new ScaleTransform();
		scale->ScaleX = k < mine ? 1 : 0;
		bar->RenderTransform = scale;  // from the left edge: RenderTransformOrigin 0
		auto cell = ref new Grid();
		cell->Margin = Thickness(2.4, 0, 2.4, 0);
		cell->Children->Append(back);
		cell->Children->Append(bar);
		Grid::SetColumn(cell, static_cast<int>(k));
		Segments->Children->Append(cell);
		if (k == mine)
		{
			_fill = ref new Storyboard();
			auto grow = ref new DoubleAnimation();
			grow->From = 0.0;
			grow->To = 1.0;
			TimeSpan d;
			d.Duration = static_cast<int64_t>(kStorySeconds * 10000000);
			grow->Duration = d;
			Storyboard::SetTarget(grow, scale);
			Storyboard::SetTargetProperty(grow, L"ScaleX");
			_fill->Children->Append(grow);
			WeakReference weak(this);
			Storyboard^ board = _fill;
			_fill->Completed += ref new EventHandler<Object^>([weak, board](Object^, Object^)
			{
				ChatMediaPage^ self = weak.Resolve<ChatMediaPage>();
				if (self != nullptr && self->_fill == board)
				{
					self->Turn(1);
				}
			});
			_fill->Begin();
		}
	}
	Segments->Visibility = Windows::UI::Xaml::Visibility::Visible;
}

void ChatMediaPage::Turn(int by)
{
	const int at = _at;
	size_t k = 0;
	while (k < _run.size() && static_cast<int>(_run[k]) != at)
	{
		++k;
	}
	if (k == _run.size())
	{
		return;
	}
	if (by > 0 && k + 1 >= _run.size())
	{
		StopFill();
		Leave();  // their last one seen
		return;
	}
	if (by < 0 && k == 0)
	{
		ShowSegments();  // their first again, from the start
		return;
	}
	GoTo(static_cast<int>(_run[by > 0 ? k + 1 : k - 1]));  // Select shows the segments
}

void ChatMediaPage::OnPressed(Object^ sender, PointerRoutedEventArgs^ e)
{
	(void) sender;
	(void) e;
	if (_fill != nullptr)
	{
		_fill->Pause();  // held: the 5 s wait
	}
}

void ChatMediaPage::OnReleased(Object^ sender, PointerRoutedEventArgs^ e)
{
	(void) sender;
	(void) e;
	if (_fill != nullptr)
	{
		_fill->Resume();
	}
}

std::function<void(ImageSource^)> ChatMediaPage::Shower(int64_t id, int level)
{
	WeakReference weak(this);
	return [weak, id, level](ImageSource^ image)
	{
		ChatMediaPage^ self = weak.Resolve<ChatMediaPage>();
		if (self == nullptr || image == nullptr)
		{
			return;
		}
		// A page dropped meanwhile asks for nothing (asked 0); a preview never replaces the file.
		for (size_t i = 0; i < self->_slots.size(); ++i)
		{
			MediaSlot &slot = self->_slots[i];
			if (slot.id == id && slot.asked >= level && slot.shown < level)
			{
				slot.image->Source = image;
				slot.shown = level;
				if (id == self->_currentId && self->_viewer)
				{
					self->_viewer->pictured();  // landing: the flier waited for this picture
				}
			}
		}
	};
}

void ChatMediaPage::Load(size_t at, int level)
{
	MediaSlot &slot = _slots[at];
	MediaItem^ item = _model->Find(slot.id);
	if (item == nullptr)
	{
		return;
	}
	String^ file = !item->IsVideo && item->Downloaded() ? Sup::Controls::LocalUri(item->Row().path) : nullptr;
	if (file == nullptr)
	{
		level = 1;  // a video, or not on the phone: its preview is all there is
	}
	if (slot.asked >= level)
	{
		return;
	}
	const int width = ScreenPixels();
	if (level == 2)
	{
		// A decode that fails (out of memory is one) leaves the preview; so it is
		// tried once more at twice the screen, which is what the page used to ask.
		const int wide = DecodeWidth(AspectOf(slot.id));
		auto show = Shower(slot.id, 2);
		Sup::Controls::DecodePicture(file, wide, [file, width, wide, show](ImageSource^ image)
		{
			if (image == nullptr && wide > 2 * width)
			{
				Sup::Controls::DecodePicture(file, 2 * width, show);
				return;
			}
			show(image);
		});
	}
	else if (!item->Thumb().empty())
	{
		Sup::Controls::DecodeJpeg(item->Thumb(), width, Shower(slot.id, 1));
	}
	else if (file != nullptr)
	{
		// The core has no preview of a photo we sent (MediaCell's rule): its file, small.
		Sup::Controls::DecodePicture(file, width / 2, Shower(slot.id, 1));
	}
	else
	{
		_model->RequestThumb(item);  // the thumb subscription shows it
		return;
	}
	slot.asked = level;
}

void ChatMediaPage::Listen(MediaItem^ item)
{
	if (_listened == item)
	{
		return;
	}
	if (_listened != nullptr)
	{
		_listened->PropertyChanged -= _listenToken;
	}
	_listened = item;
	if (item == nullptr)
	{
		return;
	}
	WeakReference weak(this);
	_listenToken = item->PropertyChanged += ref new PropertyChangedEventHandler([weak](Object^, PropertyChangedEventArgs^ e)
	{
		ChatMediaPage^ self = weak.Resolve<ChatMediaPage>();
		if (self == nullptr)
		{
			return;
		}
		if (e->PropertyName->IsEmpty())
		{
			self->Select();  // its row changed: downloaded - the file now
		}
		else
		{
			self->ShowInfo();
		}
	});
}

// The mock-up's top: who sent it, "today 20:31 - 3 of 128"; its caption at the bottom.
void ChatMediaPage::ShowInfo()
{
	MediaItem^ item = Current();
	if (item == nullptr)
	{
		return;
	}
	AppHost &host = AppHost::Current();
	Localizer &loc = host.Localizer();
	const sup::data::MediaRow &row = item->Row();
	if (row.fromMe)
	{
		Who->Text = loc.Get(L"You");
	}
	else if (!row.senderJid.empty())
	{
		Who->Text = Str(!row.senderName.empty() ? row.senderName : sup::data::phoneTitle(row.senderJid));  // a group's, a status's
	}
	else
	{
		ChatItem^ chat = host.Chats().Find(Str(_jid));
		Who->Text = chat != nullptr ? chat->Title : Str(sup::data::phoneTitle(_jid));
	}
	When->Text = host.Format().LastSeen(row.ts / 1000) + L" \x00B7 " +
		loc.Format(L"SupViewerOf", Num(static_cast<size_t>(_at) + 1), Num(_slots.size()));
	Caption->Text = Str(row.caption);
	Caption->Visibility = Shown(!row.caption.empty());

	const bool moving = row.state == sup::data::MediaState::Loading || item->Progress >= 0;
	const bool here = item->Downloaded();
	SaveButton->IsEnabled = here;
	ForwardButton->IsEnabled = here;
	ShareButton->IsEnabled = here;
	Transfer->Visibility = Shown(moving && !here);
	Transfer->IsIndeterminate = item->Progress <= 0;
	Transfer->Value = item->Progress > 0 ? item->Progress * 100 : 0;
	const bool action = !here ? !moving : item->IsVideo;
	Action->Visibility = Shown(action);
	if (action)
	{
		ActionIcon->UriSource = ref new Uri(here ? L"ms-appx:///Assets/Wa/play.png" : L"ms-appx:///Assets/Wa/download.png");
	}
	Linger();
}

// Shown or hidden over 250 ms; shown, it goes again after 3 s (Linger).
void ChatMediaPage::ShowChrome(bool shown)
{
	Bar->Visibility = Shown(shown && !Leaving());  // the phone's own way in and out
	if (_chrome == shown && Overlay->Opacity == (shown ? 1 : 0))
	{
		return;
	}
	_chrome = shown;
	const double from = Overlay->Opacity;
	Overlay->IsHitTestVisible = shown;
	Overlay->Opacity = shown ? 1 : 0;  // the end value before Begin (probes D3, D4)
	auto board = ref new Storyboard();
	Sup::Controls::Motion::AddFade(board, Overlay, from, shown ? 1 : 0, 0, kFade);
	// The top bar in from its edge and out over it, as the phone's bar at the bottom.
	const double away = -(TopBar->ActualHeight > 0 ? TopBar->ActualHeight : 100), top = TopMove->Y;
	TopMove->Y = shown ? 0 : away;
	Sup::Controls::Motion::AddSlide(board, TopMove, L"Y", top, shown ? 0 : away, 0, kFade);
	board->Completed += ref new EventHandler<Object^>([](Object^ sender, Object^)
	{
		safe_cast<Storyboard^>(sender)->Stop();
	});
	board->Begin();
}

// The chrome stays 3 s more - but for as long as a video's play or a
// download's button and progress are what the page shows, or the bar's menu
// is open.
void ChatMediaPage::Linger()
{
	const bool held = Action->Visibility == Windows::UI::Xaml::Visibility::Visible ||
		Transfer->Visibility == Windows::UI::Xaml::Visibility::Visible || Bar->IsOpen;
	if (_viewer)
	{
		_viewer->keep(held);
	}
}

// The pages not shown are collapsed so that they cannot take touches.
void ChatMediaPage::GoTo(int index)
{
	_at = index;
	for (size_t i = 0; i < _slots.size(); ++i)
	{
		_slots[i].frame->Visibility = static_cast<int>(i) == _at ? Windows::UI::Xaml::Visibility::Visible
			: Windows::UI::Xaml::Visibility::Collapsed;
	}
	Select();
}

void ChatMediaPage::OnTapped(Object^ sender, TappedRoutedEventArgs^ e)
{
	(void) sender;
	(void) e;
	if (!_viewer || !_viewer->shown())
	{
		return;  // landing or leaving
	}
	if (_story)
	{
		// The left third back, the right third on, the middle the chrome.
		const double x = e->GetPosition(Root).X, w = Root->ActualWidth;
		if (x < w / 3)
		{
			Turn(-1);
			return;
		}
		if (x > w * 2 / 3)
		{
			Turn(1);
			return;
		}
	}
	_viewer->tap();
}

void ChatMediaPage::OnFlipSizeChanged(Object^ sender, SizeChangedEventArgs^ e)
{
	(void) sender;
	for (size_t i = 0; i < _slots.size(); ++i)
	{
		_slots[i].image->Width = e->NewSize.Width;
		_slots[i].image->Height = e->NewSize.Height;
		ResetZoom(_slots[i]);  // its offsets were for the old size
	}
}

void ChatMediaPage::OnActionClick(Object^ sender, RoutedEventArgs^ e)
{
	(void) sender;
	(void) e;
	MediaItem^ item = Current();
	if (item == nullptr)
	{
		return;
	}
	if (item->Downloaded())
	{
		MediaActions::Open(item->Row());  // a video: the phone's player
	}
	else
	{
		_model->Download(item);
	}
}

void ChatMediaPage::OnSaveClick(Object^ sender, RoutedEventArgs^ e)
{
	(void) sender;
	(void) e;
	MediaItem^ item = Current();
	if (item == nullptr)
	{
		return;
	}
	Linger();
	MediaActions::Save(item->Row(), [](bool saved)
	{
		if (!saved)
		{
			try
			{
				(ref new Windows::UI::Popups::MessageDialog(
					AppHost::Current().Localizer().Get(L"CouldNotOpenMediaFile")))->ShowAsync();
			}
			catch (Exception^)
			{
				// Another dialog is up.
			}
		}
	});
}

void ChatMediaPage::OnForwardClick(Object^ sender, RoutedEventArgs^ e)
{
	(void) sender;
	(void) e;
	if (MediaItem^ item = Current())
	{
		Forwarding::Start(std::vector<sup::data::MessageRow>(1, Forwarding::RowOf(item->Row())));
	}
}

void ChatMediaPage::OnShareClick(Object^ sender, RoutedEventArgs^ e)
{
	(void) sender;
	(void) e;
	if (MediaItem^ item = Current())
	{
		MediaActions::Share(item->Row());
	}
}

void ChatMediaPage::OnDeleteClick(Object^ sender, RoutedEventArgs^ e)
{
	(void) sender;
	(void) e;
	if (MediaItem^ item = Current())
	{
		_viewer->keep(true);  // the question is up: until the list changes (ShowInfo)
		MediaActions::ConfirmDelete(item->Row());
	}
}

namespace
{
	const double kMaxZoom = 8;     // the author's choice; the picture is soft past its decoded width (Load)
	const double kMinZoom = 0.7;   // under 1 only on the way to closing (viewerPinchCloses)
	const double kZoomBack = 0.3;

	// One axis of the zoom's offset: the picture (at `at`, `size` long in a box
	// `box` long, at 1x) covers the box where it is larger and is centred where
	// smaller, so panning stops at the picture's edge, not at the black bars'.
	double ClampAxis(double offset, double box, double at, double size, double scale)
	{
		if (size * scale <= box)
		{
			return (box - size * scale) / 2 - at * scale;
		}
		const double lo = box - (at + size) * scale;
		const double hi = -at * scale;
		return offset < lo ? lo : (offset > hi ? hi : offset);
	}
}

// The zoom lives on the box around the image, so the image's own transform
// stays at rest for Leave's flight. Raw pointer events, not manipulation
// events: those never started on the page (see the header).
void ChatMediaPage::Hook(MediaSlot &slot)
{
	slot.scale = 1;
	slot.x = slot.y = 0;
	slot.image->RenderTransformOrigin = Point(0.5f, 0.5f);
	slot.image->RenderTransform = ref new CompositeTransform();
	slot.zoom->RenderTransform = ref new CompositeTransform();
	slot.zoom->IsHitTestVisible = false;  // the touch must land on the frame, which is never moved
	slot.frame->ManipulationMode = ManipulationModes::None;
	slot.frame->PointerPressed += ref new PointerEventHandler(this, &ChatMediaPage::OnTouchDown);
	slot.frame->PointerMoved += ref new PointerEventHandler(this, &ChatMediaPage::OnTouchMove);
	slot.frame->PointerReleased += ref new PointerEventHandler(this, &ChatMediaPage::OnTouchUp);
	slot.frame->PointerCanceled += ref new PointerEventHandler(this, &ChatMediaPage::OnTouchUp);
	slot.frame->PointerCaptureLost += ref new PointerEventHandler(this, &ChatMediaPage::OnTouchUp);
}

void ChatMediaPage::OnTouchDown(Object^ sender, PointerRoutedEventArgs^ e)
{
	MediaSlot *slot = PageShown();
	if (slot == nullptr || Leaving())
	{
		return;
	}
	const Point at = e->GetCurrentPoint(slot->frame)->Position;
	Touch touch = { e->Pointer->PointerId, e->Pointer, at.X, at.Y };
	_touches.push_back(touch);
	if (_touches.size() == 1)
	{
		_zooming = slot->scale > 1.01;
		_captured = false;
		_swipeX = at.X;
		_speed = 0;
		_lastTime = 0;
	}
	else
	{
		// A second finger: a pinch. At 1x the swipe so far is undone (x is only
		// the swipe's there); zoomed in, x is where the picture is - kept.
		_zooming = true;
		if (slot->scale <= 1.01)
		{
			slot->x = 0;
			ShowZoom(*slot);
		}
		Capture();
	}
	Restart();
}

void ChatMediaPage::Capture()
{
	if (!_captured)
	{
		const MediaSlot &slot = _slots[_at];
		for (size_t i = 0; i < _touches.size(); ++i)
		{
			slot.frame->CapturePointer(_touches[i].pointer);
		}
		_captured = true;
	}
}

// A finger landed or lifted: the next step measures from here, so the picture
// does not jump with the centre.
void ChatMediaPage::Restart()
{
	_lastX = _lastY = _lastSpread = 0;
	for (size_t i = 0; i < _touches.size(); ++i)
	{
		_lastX += _touches[i].x;
		_lastY += _touches[i].y;
	}
	if (_touches.empty())
	{
		return;
	}
	_lastX /= _touches.size();
	_lastY /= _touches.size();
	if (_touches.size() >= 2)
	{
		_lastSpread = std::hypot(_touches[1].x - _touches[0].x, _touches[1].y - _touches[0].y);
	}
}

void ChatMediaPage::OnTouchMove(Object^ sender, PointerRoutedEventArgs^ e)
{
	MediaSlot *slot = PageShown();
	if (slot == nullptr || Leaving())
	{
		return;
	}
	Windows::UI::Input::PointerPoint^ point = e->GetCurrentPoint(slot->frame);
	bool mine = false;
	for (size_t i = 0; i < _touches.size(); ++i)
	{
		if (_touches[i].id == e->Pointer->PointerId)
		{
			_touches[i].x = point->Position.X;
			_touches[i].y = point->Position.Y;
			mine = true;
		}
	}
	if (!mine)
	{
		return;
	}
	if (!_zooming)
	{
		const double dx = point->Position.X - _swipeX;
		if (!_captured && std::abs(dx) > 10)
		{
			Capture();  // a tap is not captured: it stays a tap
		}
		if (_captured)
		{
			if (_lastTime != 0 && point->Timestamp > _lastTime)
			{
				_speed = (dx - slot->x) / ((point->Timestamp - _lastTime) / 1000.0);  // DIP per ms
			}
			_lastTime = point->Timestamp;
			slot->x = dx;
			ShowZoom(*slot);
		}
		return;
	}
	Capture();
	double x = 0, y = 0, spread = 0;
	for (size_t i = 0; i < _touches.size(); ++i)
	{
		x += _touches[i].x;
		y += _touches[i].y;
	}
	x /= _touches.size();
	y /= _touches.size();
	double scale = slot->scale;
	if (_touches.size() >= 2)
	{
		spread = std::hypot(_touches[1].x - _touches[0].x, _touches[1].y - _touches[0].y);
		if (_lastSpread > 0)
		{
			scale = (std::max)(kMinZoom, (std::min)(kMaxZoom, slot->scale * spread / _lastSpread));
		}
	}
	// Scaling about the page's corner would slide the picture away from the
	// fingers: this keeps the point under their centre where it was.
	slot->x = x - (_lastX - slot->x) * scale / slot->scale;
	slot->y = y - (_lastY - slot->y) * scale / slot->scale;
	slot->scale = scale;
	if (scale >= 1)
	{
		ClampZoom(*slot);
	}
	ShowZoom(*slot);
	_lastX = x;
	_lastY = y;
	_lastSpread = spread;
	_viewer->drag();
}

void ChatMediaPage::OnTouchUp(Object^ sender, PointerRoutedEventArgs^ e)
{
	MediaSlot *slot = PageShown();
	bool found = false;
	for (size_t i = 0; i < _touches.size(); ++i)
	{
		if (_touches[i].id == e->Pointer->PointerId)
		{
			_touches.erase(_touches.begin() + i);
			found = true;
			break;
		}
	}
	if (!found || slot == nullptr)
	{
		return;  // CaptureLost after Released: gone already
	}
	slot->frame->ReleasePointerCapture(e->Pointer);
	if (!_touches.empty())
	{
		Restart();  // one finger lifted of two: the other goes on panning
		return;
	}
	_captured = false;
	if (Leaving())
	{
		return;
	}
	if (_zooming)
	{
		EndZoom(*slot);
		return;
	}
	// A quarter of the page or a flick of 0.5 DIP/ms turns the page: thresholds
	// by feel, not measured.
	const double dx = slot->x;
	const double w = slot->frame->ActualWidth;
	const int step = (dx < -w / 4 || _speed < -0.5) ? 1 : ((dx > w / 4 || _speed > 0.5) ? -1 : 0);
	const int to = _at + step;
	if (step != 0 && to >= 0 && to < static_cast<int>(_slots.size()))
	{
		ResetZoom(*slot);
		GoTo(to);
		return;
	}
	if (dx != 0)
	{
		slot->x = 0;
		SlideZoom(*slot, 1, dx, 0);
	}
}

// Under 1x is only a way to closing, so a pinch that rests between 0.9 and 1 goes back to 1.
void ChatMediaPage::EndZoom(MediaSlot &slot)
{
	if (Leaving())
	{
		return;
	}
	if (sup::data::viewerPinchCloses(slot.scale))
	{
		Leave();
		return;
	}
	if (slot.scale >= 1)
	{
		return;
	}
	const double fromScale = slot.scale, fromX = slot.x, fromY = slot.y;
	slot.scale = 1;
	ClampZoom(slot);
	SlideZoom(slot, fromScale, fromX, fromY);
}

void ChatMediaPage::SlideZoom(MediaSlot &slot, double fromScale, double fromX, double fromY)
{
	ShowZoom(slot);
	auto move = safe_cast<CompositeTransform^>(slot.zoom->RenderTransform);
	auto board = ref new Storyboard();
	Sup::Controls::Motion::AddSlide(board, move, L"ScaleX", fromScale, slot.scale, 0, kZoomBack);
	Sup::Controls::Motion::AddSlide(board, move, L"ScaleY", fromScale, slot.scale, 0, kZoomBack);
	Sup::Controls::Motion::AddSlide(board, move, L"TranslateX", fromX, slot.x, 0, kZoomBack);
	Sup::Controls::Motion::AddSlide(board, move, L"TranslateY", fromY, slot.y, 0, kZoomBack);
	board->Completed += ref new EventHandler<Object^>([](Object^ b, Object^) { safe_cast<Storyboard^>(b)->Stop(); });
	board->Begin();
}

void ChatMediaPage::ClampZoom(MediaSlot &slot)
{
	const double w = slot.frame->ActualWidth;
	const double h = slot.frame->ActualHeight;
	const Rect fit = FitIn(w, h, AspectOf(slot.id));
	slot.x = ClampAxis(slot.x, w, fit.X, fit.Width, slot.scale);
	slot.y = ClampAxis(slot.y, h, fit.Y, fit.Height, slot.scale);
}

void ChatMediaPage::ShowZoom(MediaSlot &slot)
{
	auto move = safe_cast<CompositeTransform^>(slot.zoom->RenderTransform);
	move->ScaleX = slot.scale;
	move->ScaleY = slot.scale;
	move->TranslateX = slot.x;
	move->TranslateY = slot.y;
}

void ChatMediaPage::ResetZoom(MediaSlot &slot)
{
	slot.scale = 1;
	slot.x = slot.y = 0;
	ShowZoom(slot);
}

// The page shown: the only one visible, so the only one touched (a sender
// compared against each page's grid found none).
MediaSlot *ChatMediaPage::PageShown()
{
	return _at >= 0 && _at < static_cast<int>(_slots.size()) ? &_slots[_at] : nullptr;
}

// Where a picture of this aspect stands on the page (Stretch Uniform), in Root's coordinates.
Rect ChatMediaPage::FitRect(double aspect)
{
	return FitIn(Root->ActualWidth, Root->ActualHeight, aspect);
}

double ChatMediaPage::AspectOf(int64_t id)
{
	// The picture the page shows, when it has it: its rect is the flight's end,
	// and a row's size can differ from the file's (the landing jumped).
	for (size_t i = 0; i < _slots.size(); ++i)
	{
		auto shown = _slots[i].id == id ? dynamic_cast<Windows::UI::Xaml::Media::Imaging::BitmapSource^>(_slots[i].image->Source) : nullptr;
		if (shown != nullptr && shown->PixelWidth > 0 && shown->PixelHeight > 0)
		{
			return static_cast<double>(shown->PixelWidth) / shown->PixelHeight;
		}
	}
	MediaItem^ item = _model ? _model->Find(id) : nullptr;
	if (item != nullptr && item->Row().width > 0 && item->Row().height > 0)
	{
		return static_cast<double>(item->Row().width) / item->Row().height;
	}
	return _from.Height > 0 ? _from.Width / _from.Height : 1;
}

// The page's own picture is there: the flight - the thumbnail, often softer -
// fades out over it in the same place (ConnectedAnimation's crossfade, at the
// end here: the page's picture is not in the flight's place before it lands).
void ChatMediaPage::Landed()
{
	Flip->Opacity = 1;  // the chrome: ViewerFlow's Bars, next
	if (g_flight.host == nullptr)
	{
		return;
	}
	auto board = ref new Storyboard();
	g_flight.host->Opacity = 0;  // the end value before Begin (probes D3, D4)
	Sup::Controls::Motion::AddFade(board, g_flight.host, 1, 0, 0, kCrossfade);
	RunFlight(board, []() { CloseFlight(); });
}

// Back or a pinch. Came by the frame's transition: back by it. Came
// by a flight: the picture as it stands now goes over the pages, the frame
// goes back quietly under the black, and the picture flies into its
// thumbnail where that stands then - when it is the one the viewer opened on
// and on screen (FlyHome) - or fades out with the black.
void ChatMediaPage::Leave()
{
	if (Frame != nullptr && Frame->CanGoBack)
	{
		_viewer->leave();  // once: ViewerFlow's Leaving
	}
}

void ChatMediaPage::GoAway()
{
	Windows::UI::Xaml::Controls::Frame^ frame = Frame;
	SetStatusBar(true);  // as it starts going: the page under has it
	StopFill();
	if (!_morphed)
	{
		frame->GoBack();
		return;
	}
	CloseFlight();  // Back over the crossfade: the page's picture is whole under it
	if (!OpenFlight())
	{
		frame->GoBack();
		return;
	}
	const int at = _at;
	MediaSlot *slot = at >= 0 && at < static_cast<int>(_slots.size()) ? &_slots[at] : nullptr;
	g_flight.shade->Opacity = 1;
	Rect fit;
	double s = 1, sx = 0, sy = 0;
	if (slot != nullptr && slot->image->Source != nullptr)
	{
		// The picture where it stands, as the finger left it (scaled around its middle).
		auto move = safe_cast<CompositeTransform^>(slot->image->RenderTransform);
		s = move->ScaleX;
		const double dy = move->TranslateY;
		const Rect root = InWindow(Root);
		fit = FitRect(AspectOf(slot->id));
		sx = (1 - s) * fit.Width / 2;
		sy = dy + (1 - s) * fit.Height / 2;
		if (slot->scale != 1 || slot->x != 0 || slot->y != 0)
		{
			// The flier starts where the zoom shows the picture, not at its fit.
			s = slot->scale;
			sx = slot->x + (s - 1) * fit.X;
			sy = slot->y + (s - 1) * fit.Y;
		}
		fit.X += root.X;
		fit.Y += root.Y;
		g_flight.flier->Source = slot->image->Source;
		g_flight.flier->Clip = nullptr;
		Canvas::SetLeft(g_flight.flier, fit.X);
		Canvas::SetTop(g_flight.flier, fit.Y);
		g_flight.flier->Width = fit.Width;
		g_flight.flier->Height = fit.Height;
		g_flight.move->ScaleX = s;
		g_flight.move->ScaleY = s;
		g_flight.move->TranslateX = sx;
		g_flight.move->TranslateY = sy;
		g_flight.flier->Visibility = Windows::UI::Xaml::Visibility::Visible;
		if (slot->id == _fromId)
		{
			g_flight.source = _source;  // home: hidden until the picture lands on it
			if (auto source = _source.Resolve<FrameworkElement>())
			{
				source->Opacity = 0;
			}
		}
	}
	else
	{
		g_flight.flier->Visibility = Windows::UI::Xaml::Visibility::Collapsed;
	}
	frame->GoBack();  // this page's entry has QuietTransitionInfo: no storyboards
	HideBar(dynamic_cast<Page^>(frame->Content));  // after BarRoom took its room with the bar
	// Once the page back is laid out: where its thumbnail stands now.
	auto token = std::make_shared<Windows::Foundation::EventRegistrationToken>();
	Grid^ host = g_flight.host;
	*token = host->LayoutUpdated += ref new EventHandler<Object^>([token, fit, s, sx, sy](Object^, Object^)
	{
		if (g_flight.host == nullptr || g_flight.board != nullptr)
		{
			return;
		}
		g_flight.host->LayoutUpdated -= *token;
		FlyHome(fit, s, sx, sy);
	});
}
