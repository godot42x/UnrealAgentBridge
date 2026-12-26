#include "Editor/AgentOverlay.h"

#include "Containers/StringConv.h"
#include "Containers/Ticker.h"
#include "Engine/Engine.h"
#include "Engine/GameViewportClient.h"
#include "Framework/Application/SlateApplication.h"
#include "GenericPlatform/GenericApplication.h"
#include "HAL/PlatformTime.h"
#include "Layout/Geometry.h"
#include "Widgets/SViewport.h"

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <windows.h>
#include "Windows/HideWindowsPlatformTypes.h"
#endif

DEFINE_LOG_CATEGORY_STATIC(LogAgentOverlay, Log, All);

namespace AgentOverlay
{
	namespace
	{
		struct FRippleVisual
		{
			FVector2D Pos = FVector2D::ZeroVector;
			double StartTime = 0.0;
			double Duration = 0.55;
			FLinearColor Color = FLinearColor::White;
		};

		struct FKeyVisual
		{
			FString Label;
			FVector2D Pos = FVector2D::ZeroVector;
			double DownTime = 0.0;
			double UpTime = 0.0;
			double HoldDurationMs = 0.0;
			bool bReleased = false;
		};

		struct FOverlayState
		{
			bool bEnabled = true;
			bool bVisible = false;
			bool bHasPointer = false;
			FVector2D Pointer = FVector2D::ZeroVector;
			FString Label;
			double LastActivity = 0.0;
			double InactivitySeconds = 6.0;
			TArray<FRippleVisual> Ripples;
			TMap<FString, FKeyVisual> Keys;
			FIntRect VirtualRect;
			FIntRect PrimaryWorkRect;
			double LastDisplayCheck = 0.0;
			bool bTickerRegistered = false;
			bool bNeedsRender = false;
			double LastRenderTime = 0.0;
#if PLATFORM_WINDOWS
			HWND Hwnd = nullptr;
			HDC MemDC = nullptr;
			HBITMAP Dib = nullptr;
			HGDIOBJ OldDib = nullptr;
			void* DibBits = nullptr;
			int32 DibWidth = 0;
			int32 DibHeight = 0;
			bool bClassRegistered = false;
#endif
		};

		FOverlayState G;
		FTSTicker::FDelegateHandle GTickerHandle;

		double NowSeconds()
		{
			return FPlatformTime::Seconds();
		}

		FString NowUtcIso()
		{
			return FDateTime::UtcNow().ToIso8601();
		}

		void InvalidateOverlay()
		{
			G.bNeedsRender = true;
		}

		void ReadDisplayMetrics(int32& OutLeft, int32& OutTop, int32& OutRight, int32& OutBottom,
		                        int32& OutWorkLeft, int32& OutWorkTop, int32& OutWorkRight, int32& OutWorkBottom)
		{
			FDisplayMetrics Metrics;
			FDisplayMetrics::RebuildDisplayMetrics(Metrics);
			FPlatformRect Virtual = Metrics.VirtualDisplayRect;
			if (Virtual.Right <= Virtual.Left || Virtual.Bottom <= Virtual.Top)
			{
				Virtual.Left = 0;
				Virtual.Top = 0;
				Virtual.Right = FMath::Max(Metrics.PrimaryDisplayWidth, 1920);
				Virtual.Bottom = FMath::Max(Metrics.PrimaryDisplayHeight, 1080);
			}
			const FPlatformRect Work = Metrics.PrimaryDisplayWorkAreaRect;
			OutLeft = Virtual.Left;
			OutTop = Virtual.Top;
			OutRight = Virtual.Right;
			OutBottom = Virtual.Bottom;
			OutWorkLeft = Work.Left;
			OutWorkTop = Work.Top;
			OutWorkRight = Work.Right;
			OutWorkBottom = Work.Bottom;
		}

		FString FormatKeyLabel(const FString& Raw)
		{
			if (Raw.Equals(TEXT("LeftMouseButton"), ESearchCase::IgnoreCase)) return TEXT("LMB");
			if (Raw.Equals(TEXT("RightMouseButton"), ESearchCase::IgnoreCase)) return TEXT("RMB");
			if (Raw.Equals(TEXT("MiddleMouseButton"), ESearchCase::IgnoreCase)) return TEXT("MMB");
			if (Raw.Equals(TEXT("SpaceBar"), ESearchCase::IgnoreCase)) return TEXT("SPACE");
			if (Raw.Equals(TEXT("LeftControl"), ESearchCase::IgnoreCase) || Raw.Equals(TEXT("Control"), ESearchCase::IgnoreCase)) return TEXT("CTRL");
			if (Raw.Equals(TEXT("LeftShift"), ESearchCase::IgnoreCase) || Raw.Equals(TEXT("Shift"), ESearchCase::IgnoreCase)) return TEXT("SHIFT");
			if (Raw.Equals(TEXT("LeftAlt"), ESearchCase::IgnoreCase) || Raw.Equals(TEXT("Alt"), ESearchCase::IgnoreCase)) return TEXT("ALT");
			return Raw.ToUpper();
		}

		bool IsMouseKey(const FString& KeyName)
		{
			return KeyName.Contains(TEXT("MouseButton"), ESearchCase::IgnoreCase);
		}

		void PruneVisuals(double Now)
		{
			G.Ripples.RemoveAll([Now](const FRippleVisual& Ripple)
			{
				return Now - Ripple.StartTime >= Ripple.Duration;
			});
			for (auto It = G.Keys.CreateIterator(); It; ++It)
			{
				FKeyVisual& Key = It.Value();
				if (Key.bReleased)
				{
					if (Now - Key.UpTime > 0.7)
					{
						It.RemoveCurrent();
					}
				}
				else if (Key.HoldDurationMs > 0.0 && Now - Key.DownTime > Key.HoldDurationMs / 1000.0 + 0.8)
				{
					It.RemoveCurrent();
				}
			}
		}

		FLinearColor WithAlpha(const FLinearColor& Color, float Alpha)
		{
			return FLinearColor(Color.R, Color.G, Color.B, Color.A * FMath::Clamp(Alpha, 0.0f, 1.0f));
		}

		struct FKeyBox
		{
			FString Label;
			double X = 0.0;
			double Y = 0.0;
			double W = 0.0;
			double H = 0.0;
			double Progress = 1.0;
			double Alpha = 1.0;
		};

		TArray<FKeyBox> LayoutKeyBoxes(double Now)
		{
			TArray<FKeyBox> Boxes;
			if (G.Keys.Num() == 0)
			{
				return Boxes;
			}
			TArray<const FKeyVisual*> Visible;
			for (const auto& Pair : G.Keys)
			{
				const FKeyVisual& Key = Pair.Value;
				if (Key.bReleased && Now - Key.UpTime > 0.7)
				{
					continue;
				}
				Visible.Add(&Key);
			}
			Visible.Sort([](const FKeyVisual& A, const FKeyVisual& B)
			{
				return A.DownTime < B.DownTime;
			});
			if (Visible.Num() > 8)
			{
				Visible.RemoveAt(0, Visible.Num() - 8);
			}
			constexpr double BoxHeight = 36.0;
			constexpr double Gap = 8.0;
			TArray<double> Widths;
			double TotalWidth = 0.0;
			for (const FKeyVisual* Key : Visible)
			{
				const double W = FMath::Clamp(24.0 + Key->Label.Len() * 10.0, 52.0, 260.0);
				Widths.Add(W);
				TotalWidth += W;
			}
			TotalWidth += Gap * FMath::Max(0, Visible.Num() - 1);
			const double CenterX = G.bHasPointer ? G.Pointer.X : (G.PrimaryWorkRect.Min.X + G.PrimaryWorkRect.Max.X) * 0.5;
			const double BaseY = G.bHasPointer
				? FMath::Max(static_cast<double>(G.PrimaryWorkRect.Min.Y) + 8.0, G.Pointer.Y - 96.0)
				: static_cast<double>(G.PrimaryWorkRect.Max.Y) - 96.0;
			double X = CenterX - TotalWidth * 0.5;
			X = FMath::Clamp(X, static_cast<double>(G.VirtualRect.Min.X) + 12.0,
				FMath::Max(static_cast<double>(G.VirtualRect.Min.X) + 12.0,
					static_cast<double>(G.VirtualRect.Max.X) - TotalWidth - 12.0));
			for (int32 Index = 0; Index < Visible.Num(); ++Index)
			{
				const FKeyVisual* Key = Visible[Index];
				FKeyBox Box;
				Box.Label = Key->Label;
				Box.X = X;
				Box.Y = BaseY;
				Box.W = Widths[Index];
				Box.H = BoxHeight;
				if (Key->HoldDurationMs > 0.0)
				{
					Box.Progress = FMath::Clamp((Now - Key->DownTime) / (Key->HoldDurationMs / 1000.0), 0.0, 1.0);
				}
				else if (!Key->bReleased)
				{
					Box.Progress = 0.55 + 0.35 * FMath::Sin(Now * 8.0);
				}
				if (Key->bReleased)
				{
					Box.Alpha = FMath::Clamp(1.0 - (Now - Key->UpTime) / 0.7, 0.0, 1.0);
				}
				Boxes.Add(Box);
				X += Box.W + Gap;
			}
			return Boxes;
		}

#if PLATFORM_WINDOWS
		// The overlay is a native layered popup (WS_EX_LAYERED + UpdateLayeredWindow) drawn with the
		// GDI+ flat API loaded from gdiplus.dll at runtime.
		//
		// Why not a Slate SWindow with EWindowTransparency::PerPixel: Slate's per-pixel path is dead
		// code in this engine (SlateApplication hardcodes bEnablePerPixelTransparency = false). A
		// PerPixel SWindow is created WS_EX_COMPOSITED with an opaque black clear value, and SWindow
		// additionally paints FCoreStyle's opaque "Window" background/border/outline images over the
		// whole client area for Normal windows without an OS border. The result on screen was an
		// opaque 3840x1080 window covering every monitor.
		// UpdateLayeredWindow with a premultiplied 32-bit DIB gives real per-pixel alpha: only the
		// HUD pixels are painted, everything else is transparent AND click-through (WS_EX_TRANSPARENT).

		constexpr int32 GpPixelFormat32bppPARGB = 0x000E200B;
		constexpr int32 GpUnitPixel = 2;
		constexpr int32 GpSmoothingModeAntiAlias = 4;
		constexpr int32 GpTextRenderingHintAntiAlias = 4;
		constexpr int32 GpFontStyleBold = 1;

		const wchar_t* const kOverlayWindowClass = L"AgentBridgeOverlayHost";

		namespace Gp
		{
			typedef void* FGraphics;
			typedef void* FBitmap;
			typedef void* FImage;
			typedef void* FBrush;
			typedef void* FPen;
			typedef void* FFont;
			typedef void* FFontFamily;
			typedef void* FStringFormat;

			struct FStartupInput
			{
				uint32 Version;
				void* DebugEventCallback;
				int32 SuppressBackgroundThread;
				int32 SuppressExternalCodecs;
			};

			struct FRectF
			{
				float X;
				float Y;
				float Width;
				float Height;
			};

			struct FApi
			{
				bool bTried = false;
				bool bReady = false;
				uintptr_t Token = 0;
				HMODULE Module = nullptr;
				int32 (__stdcall* Startup)(uintptr_t*, const FStartupInput*, void*) = nullptr;
				int32 (__stdcall* CreateBitmapFromScan0)(int32, int32, int32, int32, uint8*, FBitmap*) = nullptr;
				int32 (__stdcall* DisposeImage)(FImage) = nullptr;
				int32 (__stdcall* GetImageGraphicsContext)(FImage, FGraphics*) = nullptr;
				int32 (__stdcall* DeleteGraphics)(FGraphics) = nullptr;
				int32 (__stdcall* GraphicsClear)(FGraphics, uint32) = nullptr;
				int32 (__stdcall* SetSmoothingMode)(FGraphics, int32) = nullptr;
				int32 (__stdcall* SetTextRenderingHint)(FGraphics, int32) = nullptr;
				int32 (__stdcall* CreateSolidFill)(uint32, FBrush*) = nullptr;
				int32 (__stdcall* DeleteBrush)(FBrush) = nullptr;
				int32 (__stdcall* FillRectangle)(FGraphics, FBrush, float, float, float, float) = nullptr;
				int32 (__stdcall* FillEllipse)(FGraphics, FBrush, float, float, float, float) = nullptr;
				int32 (__stdcall* CreatePen1)(uint32, float, int32, FPen*) = nullptr;
				int32 (__stdcall* DeletePen)(FPen) = nullptr;
				int32 (__stdcall* DrawEllipse)(FGraphics, FPen, float, float, float, float) = nullptr;
				int32 (__stdcall* DrawLine)(FGraphics, FPen, float, float, float, float) = nullptr;
				int32 (__stdcall* CreateFontFamilyFromName)(const wchar_t*, void*, FFontFamily*) = nullptr;
				int32 (__stdcall* DeleteFontFamily)(FFontFamily) = nullptr;
				int32 (__stdcall* CreateFont)(FFontFamily, float, int32, int32, FFont*) = nullptr;
				int32 (__stdcall* DeleteFont)(FFont) = nullptr;
				int32 (__stdcall* CreateStringFormat)(int32, uint16, FStringFormat*) = nullptr;
				int32 (__stdcall* DeleteStringFormat)(FStringFormat) = nullptr;
				int32 (__stdcall* SetStringFormatFlags)(FStringFormat, int32) = nullptr;
				int32 (__stdcall* DrawString)(FGraphics, const wchar_t*, int32, FFont, const FRectF*, FStringFormat, FBrush) = nullptr;
			};

			FApi GApi;

			template <typename FnType>
			bool Resolve(HMODULE Module, const char* Name, FnType& Out)
			{
				Out = reinterpret_cast<FnType>(::GetProcAddress(Module, Name));
				return Out != nullptr;
			}
		}

		bool EnsureGdiplus()
		{
			if (Gp::GApi.bReady)
			{
				return true;
			}
			if (Gp::GApi.bTried)
			{
				return false;
			}
			Gp::GApi.bTried = true;
			HMODULE Module = ::LoadLibraryW(L"gdiplus.dll");
			if (Module == nullptr)
			{
				UE_LOG(LogAgentOverlay, Warning, TEXT("gdiplus.dll unavailable; overlay disabled"));
				return false;
			}
			Gp::GApi.Module = Module;
			const bool bResolved =
				Gp::Resolve(Module, "GdiplusStartup", Gp::GApi.Startup)
				&& Gp::Resolve(Module, "GdipCreateBitmapFromScan0", Gp::GApi.CreateBitmapFromScan0)
				&& Gp::Resolve(Module, "GdipDisposeImage", Gp::GApi.DisposeImage)
				&& Gp::Resolve(Module, "GdipGetImageGraphicsContext", Gp::GApi.GetImageGraphicsContext)
				&& Gp::Resolve(Module, "GdipDeleteGraphics", Gp::GApi.DeleteGraphics)
				&& Gp::Resolve(Module, "GdipGraphicsClear", Gp::GApi.GraphicsClear)
				&& Gp::Resolve(Module, "GdipSetSmoothingMode", Gp::GApi.SetSmoothingMode)
				&& Gp::Resolve(Module, "GdipSetTextRenderingHint", Gp::GApi.SetTextRenderingHint)
				&& Gp::Resolve(Module, "GdipCreateSolidFill", Gp::GApi.CreateSolidFill)
				&& Gp::Resolve(Module, "GdipDeleteBrush", Gp::GApi.DeleteBrush)
				&& Gp::Resolve(Module, "GdipFillRectangle", Gp::GApi.FillRectangle)
				&& Gp::Resolve(Module, "GdipFillEllipse", Gp::GApi.FillEllipse)
				&& Gp::Resolve(Module, "GdipCreatePen1", Gp::GApi.CreatePen1)
				&& Gp::Resolve(Module, "GdipDeletePen", Gp::GApi.DeletePen)
				&& Gp::Resolve(Module, "GdipDrawEllipse", Gp::GApi.DrawEllipse)
				&& Gp::Resolve(Module, "GdipDrawLine", Gp::GApi.DrawLine)
				&& Gp::Resolve(Module, "GdipCreateFontFamilyFromName", Gp::GApi.CreateFontFamilyFromName)
				&& Gp::Resolve(Module, "GdipDeleteFontFamily", Gp::GApi.DeleteFontFamily)
				&& Gp::Resolve(Module, "GdipCreateFont", Gp::GApi.CreateFont)
				&& Gp::Resolve(Module, "GdipDeleteFont", Gp::GApi.DeleteFont)
				&& Gp::Resolve(Module, "GdipCreateStringFormat", Gp::GApi.CreateStringFormat)
				&& Gp::Resolve(Module, "GdipDeleteStringFormat", Gp::GApi.DeleteStringFormat)
				&& Gp::Resolve(Module, "GdipSetStringFormatFlags", Gp::GApi.SetStringFormatFlags)
				&& Gp::Resolve(Module, "GdipDrawString", Gp::GApi.DrawString);
			if (!bResolved)
			{
				UE_LOG(LogAgentOverlay, Warning, TEXT("gdiplus.dll is missing exported functions; overlay disabled"));
				return false;
			}
			Gp::FStartupInput Input = {1, nullptr, 0, 0};
			if (Gp::GApi.Startup(&Gp::GApi.Token, &Input, nullptr) != 0)
			{
				UE_LOG(LogAgentOverlay, Warning, TEXT("GdiplusStartup failed; overlay disabled"));
				return false;
			}
			Gp::GApi.bReady = true;
			return true;
		}

		/** FLinearColor (linear, 0..1) -> GDI+ ARGB (sRGB 8-bit, straight alpha). */
		uint32 ToGdiArgb(const FLinearColor& Color)
		{
			const FColor Srgb = Color.ToFColor(true);
			return (static_cast<uint32>(Srgb.A) << 24)
				| (static_cast<uint32>(Srgb.R) << 16)
				| (static_cast<uint32>(Srgb.G) << 8)
				| static_cast<uint32>(Srgb.B);
		}

		void ReleaseDib()
		{
			if (G.MemDC != nullptr)
			{
				if (G.OldDib != nullptr)
				{
					::SelectObject(G.MemDC, G.OldDib);
					G.OldDib = nullptr;
				}
				::DeleteDC(G.MemDC);
				G.MemDC = nullptr;
			}
			if (G.Dib != nullptr)
			{
				::DeleteObject(G.Dib);
				G.Dib = nullptr;
			}
			G.DibBits = nullptr;
			G.DibWidth = 0;
			G.DibHeight = 0;
		}

		bool EnsureDib()
		{
			const int32 Width = FMath::Max(1, G.VirtualRect.Width());
			const int32 Height = FMath::Max(1, G.VirtualRect.Height());
			if (G.Dib != nullptr && G.DibWidth == Width && G.DibHeight == Height)
			{
				return true;
			}
			ReleaseDib();
			HDC ScreenDC = ::GetDC(nullptr);
			G.MemDC = ::CreateCompatibleDC(ScreenDC);
			::ReleaseDC(nullptr, ScreenDC);
			if (G.MemDC == nullptr)
			{
				return false;
			}
			BITMAPINFO Bmi = {};
			Bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
			Bmi.bmiHeader.biWidth = Width;
			Bmi.bmiHeader.biHeight = -Height;
			Bmi.bmiHeader.biPlanes = 1;
			Bmi.bmiHeader.biBitCount = 32;
			Bmi.bmiHeader.biCompression = BI_RGB;
			void* Bits = nullptr;
			G.Dib = ::CreateDIBSection(G.MemDC, &Bmi, DIB_RGB_COLORS, &Bits, nullptr, 0);
			if (G.Dib == nullptr || Bits == nullptr)
			{
				ReleaseDib();
				return false;
			}
			G.DibBits = Bits;
			G.OldDib = ::SelectObject(G.MemDC, G.Dib);
			G.DibWidth = Width;
			G.DibHeight = Height;
			return true;
		}

		LRESULT CALLBACK OverlayWndProc(HWND Hwnd, UINT Msg, WPARAM WParam, LPARAM LParam)
		{
			switch (Msg)
			{
			case WM_NCHITTEST:
				return HTTRANSPARENT;
			case WM_MOUSEACTIVATE:
				return MA_NOACTIVATE;
			case WM_ERASEBKGND:
				return 1;
			default:
				return ::DefWindowProcW(Hwnd, Msg, WParam, LParam);
			}
		}

		bool EnsureWindow()
		{
			if (G.Hwnd != nullptr)
			{
				return true;
			}
			if (IsRunningCommandlet() || !FSlateApplication::IsInitialized())
			{
				return false;
			}
			int32 Left = 0, Top = 0, Right = 0, Bottom = 0;
			int32 WorkLeft = 0, WorkTop = 0, WorkRight = 0, WorkBottom = 0;
			ReadDisplayMetrics(Left, Top, Right, Bottom, WorkLeft, WorkTop, WorkRight, WorkBottom);
			G.VirtualRect = FIntRect(Left, Top, Right, Bottom);
			G.PrimaryWorkRect = FIntRect(WorkLeft, WorkTop, WorkRight, WorkBottom);
			G.LastDisplayCheck = NowSeconds();
			if (!EnsureGdiplus())
			{
				return false;
			}
			const HINSTANCE Instance = ::GetModuleHandleW(nullptr);
			if (!G.bClassRegistered)
			{
				WNDCLASSEXW WindowClass = {};
				WindowClass.cbSize = sizeof(WNDCLASSEXW);
				WindowClass.lpfnWndProc = &OverlayWndProc;
				WindowClass.hInstance = Instance;
				WindowClass.lpszClassName = kOverlayWindowClass;
				if (::RegisterClassExW(&WindowClass) == 0)
				{
					UE_LOG(LogAgentOverlay, Warning, TEXT("overlay window class registration failed (err=%u)"),
						static_cast<uint32>(::GetLastError()));
					return false;
				}
				G.bClassRegistered = true;
			}
			const int32 Width = FMath::Max(1, Right - Left);
			const int32 Height = FMath::Max(1, Bottom - Top);
			G.Hwnd = ::CreateWindowExW(
				WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
				kOverlayWindowClass, L"", WS_POPUP,
				Left, Top, Width, Height, nullptr, nullptr, Instance, nullptr);
			if (G.Hwnd == nullptr)
			{
				UE_LOG(LogAgentOverlay, Warning, TEXT("overlay window creation failed (err=%u)"),
					static_cast<uint32>(::GetLastError()));
				return false;
			}
			UE_LOG(LogAgentOverlay, Log, TEXT("overlay window created (%dx%d at %d,%d)"), Width, Height, Left, Top);
			return true;
		}

		/** Paints HUD elements in desktop screen coordinates onto the layered DIB. */
		class FOverlayPainter
		{
		public:
			FOverlayPainter(Gp::FGraphics InGraphics, double InOriginX, double InOriginY)
				: Graphics(InGraphics), OriginX(InOriginX), OriginY(InOriginY)
			{
			}

			void Box(double ScreenX, double ScreenY, double WidthPx, double HeightPx, const FLinearColor& Color) const
			{
				if (WidthPx <= 0.5 || HeightPx <= 0.5)
				{
					return;
				}
				Gp::FBrush Brush = nullptr;
				if (Gp::GApi.CreateSolidFill(ToGdiArgb(Color), &Brush) != 0 || Brush == nullptr)
				{
					return;
				}
				Gp::GApi.FillRectangle(Graphics, Brush,
					static_cast<float>(ScreenX - OriginX), static_cast<float>(ScreenY - OriginY),
					static_cast<float>(WidthPx), static_cast<float>(HeightPx));
				Gp::GApi.DeleteBrush(Brush);
			}

			void CircleOutline(const FVector2D& Center, double RadiusPx, const FLinearColor& Color, float ThicknessPx) const
			{
				if (RadiusPx <= 0.5)
				{
					return;
				}
				Gp::FPen Pen = nullptr;
				if (Gp::GApi.CreatePen1(ToGdiArgb(Color), ThicknessPx, GpUnitPixel, &Pen) != 0 || Pen == nullptr)
				{
					return;
				}
				Gp::GApi.DrawEllipse(Graphics, Pen,
					static_cast<float>(Center.X - OriginX - RadiusPx), static_cast<float>(Center.Y - OriginY - RadiusPx),
					static_cast<float>(RadiusPx * 2.0), static_cast<float>(RadiusPx * 2.0));
				Gp::GApi.DeletePen(Pen);
			}

			void FilledCircle(const FVector2D& Center, double RadiusPx, const FLinearColor& Color) const
			{
				if (RadiusPx <= 0.5)
				{
					return;
				}
				Gp::FBrush Brush = nullptr;
				if (Gp::GApi.CreateSolidFill(ToGdiArgb(Color), &Brush) != 0 || Brush == nullptr)
				{
					return;
				}
				Gp::GApi.FillEllipse(Graphics, Brush,
					static_cast<float>(Center.X - OriginX - RadiusPx), static_cast<float>(Center.Y - OriginY - RadiusPx),
					static_cast<float>(RadiusPx * 2.0), static_cast<float>(RadiusPx * 2.0));
				Gp::GApi.DeleteBrush(Brush);
			}

			void Line(const FVector2D& A, const FVector2D& B, const FLinearColor& Color, float ThicknessPx) const
			{
				Gp::FPen Pen = nullptr;
				if (Gp::GApi.CreatePen1(ToGdiArgb(Color), ThicknessPx, GpUnitPixel, &Pen) != 0 || Pen == nullptr)
				{
					return;
				}
				Gp::GApi.DrawLine(Graphics, Pen,
					static_cast<float>(A.X - OriginX), static_cast<float>(A.Y - OriginY),
					static_cast<float>(B.X - OriginX), static_cast<float>(B.Y - OriginY));
				Gp::GApi.DeletePen(Pen);
			}

			void Text(Gp::FFont Font, Gp::FStringFormat Format, double ScreenX, double ScreenY,
				double WidthPx, double HeightPx, const FString& Value, const FLinearColor& Color) const
			{
				if (Font == nullptr || Value.IsEmpty() || WidthPx <= 1.0)
				{
					return;
				}
				Gp::FBrush Brush = nullptr;
				if (Gp::GApi.CreateSolidFill(ToGdiArgb(Color), &Brush) != 0 || Brush == nullptr)
				{
					return;
				}
				const FTCHARToUTF16 Utf16(*Value, Value.Len());
				const Gp::FRectF Layout{
					static_cast<float>(ScreenX - OriginX), static_cast<float>(ScreenY - OriginY),
					static_cast<float>(WidthPx), static_cast<float>(HeightPx)};
				const wchar_t* WideText = reinterpret_cast<const wchar_t*>(Utf16.Get());
				Gp::GApi.DrawString(Graphics, WideText, Utf16.Length(), Font, &Layout, Format, Brush);
				Gp::GApi.DeleteBrush(Brush);
			}

		private:
			Gp::FGraphics Graphics = nullptr;
			double OriginX = 0.0;
			double OriginY = 0.0;
		};

		void RenderOverlay()
		{
			if (G.Hwnd == nullptr || !G.bVisible || !G.bEnabled || !Gp::GApi.bReady)
			{
				return;
			}
			if (!EnsureDib())
			{
				return;
			}
			const double Now = NowSeconds();
			PruneVisuals(Now);

			Gp::FBitmap Bitmap = nullptr;
			Gp::FGraphics Graphics = nullptr;
			if (Gp::GApi.CreateBitmapFromScan0(G.DibWidth, G.DibHeight, G.DibWidth * 4,
					GpPixelFormat32bppPARGB, static_cast<uint8*>(G.DibBits), &Bitmap) != 0 || Bitmap == nullptr)
			{
				return;
			}
			if (Gp::GApi.GetImageGraphicsContext(Bitmap, &Graphics) != 0 || Graphics == nullptr)
			{
				Gp::GApi.DisposeImage(Bitmap);
				return;
			}
			Gp::GApi.SetSmoothingMode(Graphics, GpSmoothingModeAntiAlias);
			Gp::GApi.SetTextRenderingHint(Graphics, GpTextRenderingHintAntiAlias);
			Gp::GApi.GraphicsClear(Graphics, 0x00000000);

			FOverlayPainter Painter(Graphics,
				static_cast<double>(G.VirtualRect.Min.X), static_cast<double>(G.VirtualRect.Min.Y));

			Gp::FFontFamily Family = nullptr;
			Gp::FFont Font = nullptr;
			Gp::FStringFormat Format = nullptr;
			if (Gp::GApi.CreateFontFamilyFromName(L"Segoe UI", nullptr, &Family) == 0 && Family != nullptr)
			{
				Gp::GApi.CreateFont(Family, 13.0f, GpFontStyleBold, GpUnitPixel, &Font);
			}
			if (Gp::GApi.CreateStringFormat(0, 0, &Format) == 0 && Format != nullptr)
			{
				// NoWrap (0x1000) | NoClip (0x4000): 单行 HUD 文本不换行、不裁剪出括号。
				Gp::GApi.SetStringFormatFlags(Format, 0x1000 | 0x4000);
			}

			// Active indicator at the top-center of the primary work area.
			const double BannerW = 340.0;
			const double BannerH = 34.0;
			const double BannerX = (G.PrimaryWorkRect.Min.X + G.PrimaryWorkRect.Max.X) * 0.5 - BannerW * 0.5;
			const double BannerY = G.PrimaryWorkRect.Min.Y + 10.0;
			Painter.Box(BannerX, BannerY, BannerW, BannerH, FLinearColor(0.03f, 0.05f, 0.08f, 0.82f));
			const float Pulse = 0.65f + 0.35f * FMath::Sin(static_cast<float>(Now) * 5.0f);
			Painter.Box(BannerX + 12.0, BannerY + 11.0, 12.0, 12.0, FLinearColor(0.10f, 0.95f, 0.62f, Pulse));
			FString BannerText = TEXT("AGENT CONTROLLING");
			if (!G.Label.IsEmpty())
			{
				BannerText += TEXT("  ·  ") + G.Label;
			}
			Painter.Text(Font, Format, BannerX + 34.0, BannerY + 8.0, BannerW - 44.0, 20.0, BannerText,
				FLinearColor(0.92f, 0.97f, 1.0f, 0.96f));

			// Click/tap ripples.
			for (const FRippleVisual& Ripple : G.Ripples)
			{
				const float Age = static_cast<float>(FMath::Clamp((Now - Ripple.StartTime) / Ripple.Duration, 0.0, 1.0));
				const double Radius = 10.0 + 42.0 * Age;
				const float Alpha = (1.0f - Age) * 0.95f;
				Painter.CircleOutline(Ripple.Pos, Radius, WithAlpha(Ripple.Color, Alpha), 3.0f);
				Painter.CircleOutline(Ripple.Pos, FMath::Max(2.0, Radius * 0.55), WithAlpha(Ripple.Color, Alpha * 0.55f), 2.0f);
			}

			// Agent pointer / aim crosshair.
			if (G.bHasPointer)
			{
				const FLinearColor PointerColor(0.20f, 0.92f, 1.0f, 0.95f);
				const double Arm = 18.0;
				Painter.Line(G.Pointer + FVector2D(-Arm, 0.0), G.Pointer + FVector2D(Arm, 0.0), PointerColor, 2.2f);
				Painter.Line(G.Pointer + FVector2D(0.0, -Arm), G.Pointer + FVector2D(0.0, Arm), PointerColor, 2.2f);
				Painter.CircleOutline(G.Pointer, 11.0, PointerColor, 2.0f);
				Painter.FilledCircle(G.Pointer, 2.5, PointerColor);
			}

			// Keycap/HUD tips near the pointer (or bottom-center) with hold progress.
			for (const FKeyBox& Box : LayoutKeyBoxes(Now))
			{
				const float Alpha = static_cast<float>(Box.Alpha);
				Painter.Box(Box.X, Box.Y, Box.W, Box.H, FLinearColor(0.04f, 0.06f, 0.10f, 0.86f * Alpha));
				Painter.Box(Box.X + 2.0, Box.Y + 2.0, Box.W - 4.0, 2.0, FLinearColor(0.20f, 0.92f, 1.0f, 0.85f * Alpha));
				Painter.Text(Font, Format, Box.X + 8.0, Box.Y + 6.0, Box.W - 16.0, 20.0, Box.Label,
					FLinearColor(0.94f, 0.98f, 1.0f, Alpha));
				const double BarW = FMath::Max(0.0, Box.W - 16.0);
				Painter.Box(Box.X + 8.0, Box.Y + Box.H - 7.0, BarW, 3.0, FLinearColor(1.0f, 1.0f, 1.0f, 0.18f * Alpha));
				Painter.Box(Box.X + 8.0, Box.Y + Box.H - 7.0, BarW * FMath::Clamp(Box.Progress, 0.0, 1.0), 3.0,
					FLinearColor(0.20f, 0.95f, 0.68f, 0.95f * Alpha));
			}

			if (Format != nullptr)
			{
				Gp::GApi.DeleteStringFormat(Format);
			}
			if (Font != nullptr)
			{
				Gp::GApi.DeleteFont(Font);
			}
			if (Family != nullptr)
			{
				Gp::GApi.DeleteFontFamily(Family);
			}
			Gp::GApi.DeleteGraphics(Graphics);
			Gp::GApi.DisposeImage(Bitmap);

			// BLENDFUNCTION{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA}: 逐像素 alpha 混合到桌面。
			POINT Dst{static_cast<LONG>(G.VirtualRect.Min.X), static_cast<LONG>(G.VirtualRect.Min.Y)};
			POINT Src{0, 0};
			SIZE Size{G.DibWidth, G.DibHeight};
			BLENDFUNCTION Blend{};
			Blend.BlendOp = AC_SRC_OVER;
			Blend.BlendFlags = 0;
			Blend.SourceConstantAlpha = 255;
			Blend.AlphaFormat = AC_SRC_ALPHA;
			::UpdateLayeredWindow(G.Hwnd, nullptr, &Dst, &Size, G.MemDC, &Src, 0, &Blend, ULW_ALPHA);
			G.LastRenderTime = Now;
			G.bNeedsRender = false;
		}
#else
		// 只有 Windows 有原生分层 overlay 窗口；其它平台不可见（状态/软件合成仍可用）。
		bool EnsureWindow()
		{
			return false;
		}

		void RenderOverlay()
		{
		}
#endif

		void UpdateDisplayRect(bool bForce)
		{
			const double Now = NowSeconds();
			if (!bForce && Now - G.LastDisplayCheck < 0.5)
			{
				return;
			}
			G.LastDisplayCheck = Now;
			int32 Left = 0, Top = 0, Right = 0, Bottom = 0;
			int32 WorkLeft = 0, WorkTop = 0, WorkRight = 0, WorkBottom = 0;
			ReadDisplayMetrics(Left, Top, Right, Bottom, WorkLeft, WorkTop, WorkRight, WorkBottom);
			const FIntRect NewVirtual(Left, Top, Right, Bottom);
			const FIntRect NewWork(WorkLeft, WorkTop, WorkRight, WorkBottom);
			if (NewVirtual != G.VirtualRect || NewWork != G.PrimaryWorkRect)
			{
				G.VirtualRect = NewVirtual;
				G.PrimaryWorkRect = NewWork;
#if PLATFORM_WINDOWS
				if (G.Hwnd != nullptr)
				{
					::SetWindowPos(G.Hwnd, HWND_TOPMOST, Left, Top,
						FMath::Max(1, Right - Left), FMath::Max(1, Bottom - Top),
						SWP_NOACTIVATE | SWP_NOOWNERZORDER);
					ReleaseDib();
				}
#endif
				InvalidateOverlay();
			}
		}

		void ShowOverlay()
		{
			if (!EnsureWindow())
			{
				G.bVisible = false;
				return;
			}
#if PLATFORM_WINDOWS
			if (!G.bVisible)
			{
				// SW_SHOWNOACTIVATE: 显示但不激活（不抢前台焦点）。
				::ShowWindow(G.Hwnd, SW_SHOWNOACTIVATE);
				::SetWindowPos(G.Hwnd, HWND_TOPMOST, 0, 0, 0, 0,
					SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
			}
			G.bVisible = G.Hwnd != nullptr;
			if (G.bVisible)
			{
				RenderOverlay();
			}
#endif
		}

		void HideInternal()
		{
#if PLATFORM_WINDOWS
			if (G.Hwnd != nullptr)
			{
				::ShowWindow(G.Hwnd, SW_HIDE);
			}
#endif
			G.bVisible = false;
			G.Ripples.Reset();
			G.Keys.Reset();
			G.bHasPointer = false;
			G.bNeedsRender = false;
		}

		void WakeInternal(const FString& Label)
		{
			if (!G.bEnabled)
			{
				return;
			}
			const double Now = NowSeconds();
			G.LastActivity = Now;
			if (!Label.IsEmpty())
			{
				G.Label = Label;
			}
			ShowOverlay();
			UpdateDisplayRect(true);
			InvalidateOverlay();
		}

		void KeyDownInternal(const FString& KeyName, double HoldDurationMs)
		{
			if (KeyName.IsEmpty())
			{
				return;
			}
			const double Now = NowSeconds();
			const FString Label = FormatKeyLabel(KeyName);
			FKeyVisual& Key = G.Keys.FindOrAdd(Label);
			Key.Label = Label;
			Key.DownTime = Now;
			Key.UpTime = 0.0;
			Key.HoldDurationMs = FMath::Max(0.0, HoldDurationMs);
			Key.bReleased = false;
			Key.Pos = G.Pointer;
		}

		void KeyUpInternal(const FString& KeyName)
		{
			if (KeyName.IsEmpty())
			{
				return;
			}
			const FString Label = FormatKeyLabel(KeyName);
			if (FKeyVisual* Key = G.Keys.Find(Label))
			{
				Key->UpTime = NowSeconds();
				Key->bReleased = true;
			}
		}

		FVector2D PieViewportCenter()
		{
			if (GEngine != nullptr && GEngine->GameViewport != nullptr)
			{
				if (TSharedPtr<SViewport> Viewport = GEngine->GameViewport->GetGameViewportWidget())
				{
					const FGeometry& Geometry = Viewport->GetTickSpaceGeometry();
					const FVector2D Pos = FVector2D(Geometry.GetAbsolutePosition().X, Geometry.GetAbsolutePosition().Y);
					const FVector2D Size = FVector2D(Geometry.GetAbsoluteSize().X, Geometry.GetAbsoluteSize().Y);
					if (Size.X > 1.0 && Size.Y > 1.0)
					{
						return Pos + Size * 0.5;
					}
				}
			}
			return FVector2D(
				(G.PrimaryWorkRect.Min.X + G.PrimaryWorkRect.Max.X) * 0.5,
				(G.PrimaryWorkRect.Min.Y + G.PrimaryWorkRect.Max.Y) * 0.5);
		}

		void DrawCompositeLine(TArray<FColor>& Pixels, FIntPoint Size, const FIntRect& ScreenRect,
		                       const FVector2D& A, const FVector2D& B, const FLinearColor& Color, int32 Thickness)
		{
			const double W = FMath::Max(1, ScreenRect.Width());
			const double H = FMath::Max(1, ScreenRect.Height());
			const double SX = Size.X / W;
			const double SY = Size.Y / H;
			const FVector2D SA((A.X - ScreenRect.Min.X) * SX, (A.Y - ScreenRect.Min.Y) * SY);
			const FVector2D SB((B.X - ScreenRect.Min.X) * SX, (B.Y - ScreenRect.Min.Y) * SY);
			const int32 Steps = FMath::Max(1, FMath::CeilToInt32(FVector2D::Distance(SA, SB)));
			for (int32 Step = 0; Step <= Steps; ++Step)
			{
				const double T = static_cast<double>(Step) / Steps;
				const int32 CX = FMath::RoundToInt(SA.X + (SB.X - SA.X) * T);
				const int32 CY = FMath::RoundToInt(SA.Y + (SB.Y - SA.Y) * T);
				for (int32 DY = -Thickness / 2; DY <= Thickness / 2; ++DY)
				{
					for (int32 DX = -Thickness / 2; DX <= Thickness / 2; ++DX)
					{
						const int32 X = CX + DX;
						const int32 Y = CY + DY;
						if (X >= 0 && Y >= 0 && X < Size.X && Y < Size.Y)
						{
							Pixels[Y * Size.X + X] = FLinearColor::LerpUsingHSV(
								FLinearColor(Pixels[Y * Size.X + X]), Color, Color.A).ToFColor(false);
						}
					}
				}
			}
		}

		void DrawCompositeBox(TArray<FColor>& Pixels, FIntPoint Size, const FIntRect& ScreenRect,
		                      double X, double Y, double W, double H, const FLinearColor& Color)
		{
			const double SW = FMath::Max(1, ScreenRect.Width());
			const double SH = FMath::Max(1, ScreenRect.Height());
			const double ScaleX = Size.X / SW;
			const double ScaleY = Size.Y / SH;
			const int32 X0 = FMath::RoundToInt((X - ScreenRect.Min.X) * ScaleX);
			const int32 Y0 = FMath::RoundToInt((Y - ScreenRect.Min.Y) * ScaleY);
			const int32 X1 = FMath::RoundToInt((X + W - ScreenRect.Min.X) * ScaleX);
			const int32 Y1 = FMath::RoundToInt((Y + H - ScreenRect.Min.Y) * ScaleY);
			for (int32 PY = FMath::Max(0, Y0); PY < FMath::Min(Size.Y, Y1); ++PY)
			{
				for (int32 PX = FMath::Max(0, X0); PX < FMath::Min(Size.X, X1); ++PX)
				{
					Pixels[PY * Size.X + PX] = FLinearColor::LerpUsingHSV(
						FLinearColor(Pixels[PY * Size.X + PX]), Color, Color.A).ToFColor(false);
				}
			}
		}
	}

	void Wake(const FString& Label)
	{
		WakeInternal(Label);
	}

	void NotifyPointer(const FVector2D& ScreenPos)
	{
		if (!G.bEnabled)
		{
			return;
		}
		WakeInternal(FString());
		G.Pointer = ScreenPos;
		G.bHasPointer = true;
		InvalidateOverlay();
	}

	void NotifyMouseButton(const FVector2D& ScreenPos, const FString& Button, bool bDown)
	{
		if (!G.bEnabled)
		{
			return;
		}
		WakeInternal(FString());
		G.Pointer = ScreenPos;
		G.bHasPointer = true;
		FLinearColor Color(0.20f, 0.92f, 1.0f, 1.0f);
		if (Button.Equals(TEXT("right"), ESearchCase::IgnoreCase))
		{
			Color = FLinearColor(1.0f, 0.55f, 0.15f, 1.0f);
		}
		else if (Button.Equals(TEXT("middle"), ESearchCase::IgnoreCase))
		{
			Color = FLinearColor(0.75f, 0.45f, 1.0f, 1.0f);
		}
		if (bDown)
		{
			FRippleVisual Ripple;
			Ripple.Pos = ScreenPos;
			Ripple.StartTime = NowSeconds();
			Ripple.Color = Color;
			G.Ripples.Add(Ripple);
			const FString KeyName = Button.Equals(TEXT("right"), ESearchCase::IgnoreCase)
				? TEXT("RightMouseButton")
				: Button.Equals(TEXT("middle"), ESearchCase::IgnoreCase)
					? TEXT("MiddleMouseButton")
					: TEXT("LeftMouseButton");
			KeyDownInternal(KeyName, 0.0);
		}
		else
		{
			const FString KeyName = Button.Equals(TEXT("right"), ESearchCase::IgnoreCase)
				? TEXT("RightMouseButton")
				: Button.Equals(TEXT("middle"), ESearchCase::IgnoreCase)
					? TEXT("MiddleMouseButton")
					: TEXT("LeftMouseButton");
			KeyUpInternal(KeyName);
		}
		InvalidateOverlay();
	}

	void NotifyWheel(const FVector2D& ScreenPos, float Delta)
	{
		if (!G.bEnabled)
		{
			return;
		}
		WakeInternal(FString());
		G.Pointer = ScreenPos;
		G.bHasPointer = true;
		const FString Label = Delta >= 0.0f ? TEXT("WHEEL ↑") : TEXT("WHEEL ↓");
		FKeyVisual& Key = G.Keys.FindOrAdd(Label);
		Key.Label = Label;
		Key.DownTime = NowSeconds();
		Key.HoldDurationMs = 350.0;
		Key.bReleased = true;
		Key.UpTime = Key.DownTime + 0.35;
		Key.Pos = ScreenPos;
		InvalidateOverlay();
	}

	void NotifyKeyDown(const FString& KeyName, double HoldDurationMs)
	{
		if (!G.bEnabled)
		{
			return;
		}
		WakeInternal(FString());
		KeyDownInternal(KeyName, HoldDurationMs);
		if (IsMouseKey(KeyName))
		{
			FRippleVisual Ripple;
			Ripple.Pos = G.Pointer;
			Ripple.StartTime = NowSeconds();
			Ripple.Color = FLinearColor(0.20f, 0.92f, 1.0f, 1.0f);
			G.Ripples.Add(Ripple);
		}
		InvalidateOverlay();
	}

	void NotifyKeyUp(const FString& KeyName)
	{
		if (!G.bEnabled)
		{
			return;
		}
		G.LastActivity = NowSeconds();
		KeyUpInternal(KeyName);
		InvalidateOverlay();
	}

	void NotifyText(const FString& Text)
	{
		if (!G.bEnabled || Text.IsEmpty())
		{
			return;
		}
		WakeInternal(FString());
		FString Snippet = Text;
		Snippet.ReplaceInline(TEXT("\n"), TEXT(" "));
		Snippet.ReplaceInline(TEXT("\r"), TEXT(" "));
		if (Snippet.Len() > 26)
		{
			Snippet = Snippet.Left(25) + TEXT("…");
		}
		const FString Label = FString::Printf(TEXT("TYPE  %s"), *Snippet);
		FKeyVisual& Key = G.Keys.FindOrAdd(Label);
		Key.Label = Label;
		Key.DownTime = NowSeconds();
		Key.HoldDurationMs = 450.0;
		Key.bReleased = true;
		Key.UpTime = Key.DownTime + 0.45;
		Key.Pos = G.Pointer;
		InvalidateOverlay();
	}

	void NotifyPieAction(const FString& Action, const FString& KeyName, double DurationMs)
	{
		if (!G.bEnabled)
		{
			return;
		}
		const FVector2D Center = PieViewportCenter();
		auto AddMouseRipple = [&]()
		{
			if (IsMouseKey(KeyName))
			{
				FRippleVisual Ripple;
				Ripple.Pos = Center;
				Ripple.StartTime = NowSeconds();
				Ripple.Color = FLinearColor(0.20f, 0.92f, 1.0f, 1.0f);
				G.Ripples.Add(Ripple);
			}
		};
		if (Action == TEXT("key_down"))
		{
			NotifyPointer(Center);
			WakeInternal(FString());
			KeyDownInternal(KeyName, 0.0);
			AddMouseRipple();
			InvalidateOverlay();
			return;
		}
		if (Action == TEXT("key_up"))
		{
			NotifyPointer(Center);
			KeyUpInternal(KeyName);
			InvalidateOverlay();
			return;
		}
		if (Action == TEXT("tap") || Action == TEXT("hold"))
		{
			NotifyPointer(Center);
			WakeInternal(FString());
			KeyDownInternal(KeyName, DurationMs > 0.0 ? DurationMs : 80.0);
			AddMouseRipple();
			InvalidateOverlay();
			return;
		}
		if (Action == TEXT("release_all"))
		{
			NotifyPointer(Center);
			for (auto& Pair : G.Keys)
			{
				if (!Pair.Value.bReleased)
				{
					Pair.Value.UpTime = NowSeconds();
					Pair.Value.bReleased = true;
				}
			}
			InvalidateOverlay();
			return;
		}
		// look_delta / look_at / teleport: show the aim/cursor marker at the PIE viewport.
		NotifyPointer(Center);
	}

	void NotifyPieStopped()
	{
		HideInternal();
	}

	void Hide()
	{
		HideInternal();
	}

	void SetEnabled(bool bEnabled)
	{
		G.bEnabled = bEnabled;
		if (!bEnabled)
		{
			HideInternal();
		}
	}

	bool IsEnabled()
	{
		return G.bEnabled;
	}

	void SetInactivitySeconds(double Seconds)
	{
		G.InactivitySeconds = FMath::Clamp(Seconds, 0.5, 120.0);
	}

	TSharedPtr<FJsonObject> StateJson()
	{
		const double Now = NowSeconds();
		PruneVisuals(Now);
		TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
		Data->SetBoolField(TEXT("available"), !IsRunningCommandlet());
		Data->SetBoolField(TEXT("enabled"), G.bEnabled);
		Data->SetBoolField(TEXT("visible"), G.bVisible);
		Data->SetBoolField(TEXT("active"), G.bVisible && G.bEnabled);
		Data->SetStringField(TEXT("label"), G.Label);
		Data->SetNumberField(TEXT("inactivityTimeoutS"), G.InactivitySeconds);
		Data->SetStringField(TEXT("lastActivityUtc"), G.LastActivity > 0.0
			? FDateTime::UtcNow().ToIso8601() : FString());
		Data->SetNumberField(TEXT("secondsSinceActivity"), G.LastActivity > 0.0 ? Now - G.LastActivity : -1.0);
		if (G.bHasPointer)
		{
			TSharedPtr<FJsonObject> Pointer = MakeShared<FJsonObject>();
			Pointer->SetNumberField(TEXT("x"), G.Pointer.X);
			Pointer->SetNumberField(TEXT("y"), G.Pointer.Y);
			Data->SetObjectField(TEXT("pointer"), Pointer);
		}
		TArray<TSharedPtr<FJsonValue>> KeyRows;
		for (const auto& Pair : G.Keys)
		{
			TSharedPtr<FJsonObject> Key = MakeShared<FJsonObject>();
			Key->SetStringField(TEXT("key"), Pair.Value.Label);
			Key->SetBoolField(TEXT("released"), Pair.Value.bReleased);
			Key->SetNumberField(TEXT("holdDurationMs"), Pair.Value.HoldDurationMs);
			KeyRows.Add(MakeShared<FJsonValueObject>(Key));
		}
		Data->SetArrayField(TEXT("keyTips"), KeyRows);
		Data->SetNumberField(TEXT("rippleCount"), G.Ripples.Num());
		TSharedPtr<FJsonObject> Rect = MakeShared<FJsonObject>();
		Rect->SetNumberField(TEXT("left"), G.VirtualRect.Min.X);
		Rect->SetNumberField(TEXT("top"), G.VirtualRect.Min.Y);
		Rect->SetNumberField(TEXT("right"), G.VirtualRect.Max.X);
		Rect->SetNumberField(TEXT("bottom"), G.VirtualRect.Max.Y);
		Data->SetObjectField(TEXT("screenRect"), Rect);
		// 原生分层窗口（WS_EX_LAYERED|WS_EX_TRANSPARENT|WS_EX_TOPMOST）本身就是置顶 + 点击穿透。
		Data->SetBoolField(TEXT("topmost"), true);
		Data->SetBoolField(TEXT("clickThrough"), true);
		return Data;
	}

	void CompositeIntoPixels(TArray<FColor>& Pixels, FIntPoint Size, const FIntRect& ScreenRect)
	{
		if (!G.bEnabled || !G.bVisible || Size.X <= 0 || Size.Y <= 0 || Pixels.Num() < Size.X * Size.Y)
		{
			return;
		}
		const double Now = NowSeconds();
		PruneVisuals(Now);
		// Active indicator banner (same placement as on-screen paint).
		const double BannerW = 340.0;
		const double BannerH = 34.0;
		const double BannerX = (G.PrimaryWorkRect.Min.X + G.PrimaryWorkRect.Max.X) * 0.5 - BannerW * 0.5;
		const double BannerY = G.PrimaryWorkRect.Min.Y + 10.0;
		DrawCompositeBox(Pixels, Size, ScreenRect, BannerX, BannerY, BannerW, BannerH,
			FLinearColor(0.03f, 0.05f, 0.08f, 0.82f));
		DrawCompositeBox(Pixels, Size, ScreenRect, BannerX + 12.0, BannerY + 11.0, 12.0, 12.0,
			FLinearColor(0.10f, 0.95f, 0.62f, 0.95f));
		for (const FRippleVisual& Ripple : G.Ripples)
		{
			const float Age = static_cast<float>(FMath::Clamp((Now - Ripple.StartTime) / Ripple.Duration, 0.0, 1.0));
			const double Radius = 10.0 + 42.0 * Age;
			const float Alpha = (1.0f - Age) * 0.95f;
			constexpr int32 Segments = 24;
			FVector2D Previous;
			for (int32 Index = 0; Index <= Segments; ++Index)
			{
				const double Angle = 2.0 * PI * Index / Segments;
				const FVector2D Point = Ripple.Pos + FVector2D(FMath::Cos(Angle), FMath::Sin(Angle)) * Radius;
				if (Index > 0)
				{
					DrawCompositeLine(Pixels, Size, ScreenRect, Previous, Point,
						WithAlpha(Ripple.Color, Alpha), 2);
				}
				Previous = Point;
			}
		}
		if (G.bHasPointer)
		{
			const FLinearColor PointerColor(0.20f, 0.92f, 1.0f, 0.95f);
			DrawCompositeLine(Pixels, Size, ScreenRect, G.Pointer + FVector2D(-18.0, 0.0),
				G.Pointer + FVector2D(18.0, 0.0), PointerColor, 2);
			DrawCompositeLine(Pixels, Size, ScreenRect, G.Pointer + FVector2D(0.0, -18.0),
				G.Pointer + FVector2D(0.0, 18.0), PointerColor, 2);
			DrawCompositeBox(Pixels, Size, ScreenRect, G.Pointer.X - 3.0, G.Pointer.Y - 3.0, 6.0, 6.0,
				PointerColor);
		}
		for (const FKeyBox& Box : LayoutKeyBoxes(Now))
		{
			const float Alpha = static_cast<float>(Box.Alpha);
			DrawCompositeBox(Pixels, Size, ScreenRect, Box.X, Box.Y, Box.W, Box.H,
				FLinearColor(0.04f, 0.06f, 0.10f, 0.86f * Alpha));
			DrawCompositeBox(Pixels, Size, ScreenRect, Box.X + 2.0, Box.Y + 2.0, Box.W - 4.0, 3.0,
				FLinearColor(0.20f, 0.92f, 1.0f, 0.85f * Alpha));
			const double BarW = FMath::Max(0.0, Box.W - 16.0);
			DrawCompositeBox(Pixels, Size, ScreenRect, Box.X + 8.0, Box.Y + Box.H - 8.0,
				BarW * FMath::Clamp(Box.Progress, 0.0, 1.0), 4.0,
				FLinearColor(0.20f, 0.95f, 0.68f, 0.95f * Alpha));
		}
	}

	bool Tick(float DeltaSeconds)
	{
		if (!G.bEnabled || !G.bVisible)
		{
			return true;
		}
		const double Now = NowSeconds();
		UpdateDisplayRect(false);
		PruneVisuals(Now);
		if (G.InactivitySeconds > 0.0 && Now - G.LastActivity >= G.InactivitySeconds)
		{
			HideInternal();
			return true;
		}
		// 动画（横幅呼吸点、涟漪、按键进度条）按 30Hz 重绘即可，不必每帧重传整屏 DIB。
		if (G.bNeedsRender || Now - G.LastRenderTime >= (1.0 / 30.0))
		{
			RenderOverlay();
		}
		return true;
	}

	void Shutdown()
	{
		if (GTickerHandle.IsValid())
		{
			FTSTicker::GetCoreTicker().RemoveTicker(GTickerHandle);
			GTickerHandle.Reset();
		}
		G.bTickerRegistered = false;
		HideInternal();
#if PLATFORM_WINDOWS
		if (G.Hwnd != nullptr)
		{
			::DestroyWindow(G.Hwnd);
			G.Hwnd = nullptr;
		}
		ReleaseDib();
#endif
	}

	void RegisterTicker()
	{
		if (GTickerHandle.IsValid())
		{
			return;
		}
		G.bTickerRegistered = true;
		GTickerHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([](float DeltaSeconds)
		{
			return AgentOverlay::Tick(DeltaSeconds);
		}));
	}
}
