#include "Editor/AgentOverlay.h"

#include "Containers/Ticker.h"
#include "Engine/Engine.h"
#include "Engine/GameViewportClient.h"
#include "Framework/Application/SlateApplication.h"
#include "GenericPlatform/GenericApplication.h"
#include "HAL/PlatformTime.h"
#include "Layout/Geometry.h"
#include "Rendering/DrawElements.h"
#include "Styling/CoreStyle.h"
#include "Styling/SlateBrush.h"
#include "Widgets/SOverlay.h"
#include "Widgets/SLeafWidget.h"
#include "Widgets/SViewport.h"
#include "Widgets/SWindow.h"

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
			TSharedPtr<SWindow> Window;
			TSharedPtr<SWidget> OverlayWidget;
			FIntRect VirtualRect;
			FIntRect PrimaryWorkRect;
			double LastDisplayCheck = 0.0;
			bool bTickerRegistered = false;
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
			if (G.OverlayWidget.IsValid())
			{
				G.OverlayWidget->Invalidate(EInvalidateWidgetReason::Paint);
			}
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
				if (G.Window.IsValid())
				{
					G.Window->ReshapeWindow(FSlateRect(Left, Top, Right, Bottom));
					InvalidateOverlay();
				}
			}
		}

		/** Draw a thin line in desktop screen coordinates. */
		void PaintLine(FSlateWindowElementList& OutDrawElements, const FGeometry& Geometry, int32 Layer,
		               const FVector2D& A, const FVector2D& B, const FLinearColor& Color, float ThicknessPx)
		{
			const float Scale = Geometry.Scale > 0.0f ? Geometry.Scale : 1.0f;
			const FVector2D LA = Geometry.AbsoluteToLocal(A);
			const FVector2D LB = Geometry.AbsoluteToLocal(B);
			TArray<FVector2f> Points;
			Points.Add(FVector2f(LA.X, LA.Y));
			Points.Add(FVector2f(LB.X, LB.Y));
			FSlateDrawElement::MakeLines(OutDrawElements, Layer, Geometry.ToPaintGeometry(), Points,
				ESlateDrawEffect::None, Color, true, FMath::Max(1.0f, ThicknessPx / Scale));
		}

		void PaintCircle(FSlateWindowElementList& OutDrawElements, const FGeometry& Geometry, int32 Layer,
		                 const FVector2D& Center, double RadiusPx, const FLinearColor& Color, float ThicknessPx)
		{
			if (RadiusPx <= 0.5)
			{
				return;
			}
			const float Scale = Geometry.Scale > 0.0f ? Geometry.Scale : 1.0f;
			const FVector2D LCenter = Geometry.AbsoluteToLocal(Center);
			const double LocalRadius = RadiusPx / Scale;
			TArray<FVector2f> Points;
			constexpr int32 Segments = 28;
			Points.Reserve(Segments + 1);
			for (int32 Index = 0; Index <= Segments; ++Index)
			{
				const double Angle = (2.0 * PI * Index) / Segments;
				Points.Add(FVector2f(
					LCenter.X + LocalRadius * FMath::Cos(Angle),
					LCenter.Y + LocalRadius * FMath::Sin(Angle)));
			}
			FSlateDrawElement::MakeLines(OutDrawElements, Layer, Geometry.ToPaintGeometry(), Points,
				ESlateDrawEffect::None, Color, true, FMath::Max(1.0f, ThicknessPx / Scale));
		}

		void PaintBox(FSlateWindowElementList& OutDrawElements, const FGeometry& Geometry, int32 Layer,
		              double ScreenX, double ScreenY, double WidthPx, double HeightPx, const FLinearColor& Color)
		{
			if (WidthPx <= 0.5 || HeightPx <= 0.5)
			{
				return;
			}
			const float Scale = Geometry.Scale > 0.0f ? Geometry.Scale : 1.0f;
			const FVector2D Local = Geometry.AbsoluteToLocal(FVector2D(ScreenX, ScreenY));
			const FVector2f LocalSize(WidthPx / Scale, HeightPx / Scale);
			const FPaintGeometry PaintGeometry = Geometry.ToPaintGeometry(
				LocalSize, FSlateLayoutTransform(FVector2f(Local.X, Local.Y)));
			const FSlateBrush* WhiteBrush = FCoreStyle::Get().GetBrush("WhiteBrush");
			if (WhiteBrush != nullptr)
			{
				FSlateDrawElement::MakeBox(OutDrawElements, Layer, PaintGeometry, WhiteBrush,
					ESlateDrawEffect::None, Color);
			}
		}

		void PaintText(FSlateWindowElementList& OutDrawElements, const FGeometry& Geometry, int32 Layer,
		               double ScreenX, double ScreenY, double WidthPx, double HeightPx,
		               const FString& Text, float FontSizePx, const FLinearColor& Color)
		{
			const float Scale = Geometry.Scale > 0.0f ? Geometry.Scale : 1.0f;
			const FVector2D Local = Geometry.AbsoluteToLocal(FVector2D(ScreenX, ScreenY));
			const FVector2f LocalSize(WidthPx / Scale, HeightPx / Scale);
			const FPaintGeometry PaintGeometry = Geometry.ToPaintGeometry(
				LocalSize, FSlateLayoutTransform(FVector2f(Local.X, Local.Y)));
			const FSlateFontInfo Font = FCoreStyle::GetDefaultFontStyle("Bold", FontSizePx / Scale);
			FSlateDrawElement::MakeText(OutDrawElements, Layer, PaintGeometry, Text, Font,
				ESlateDrawEffect::None, Color);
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

		FLinearColor WithAlpha(const FLinearColor& Color, float Alpha)
		{
			return FLinearColor(Color.R, Color.G, Color.B, Color.A * FMath::Clamp(Alpha, 0.0f, 1.0f));
		}

		class SAgentOverlayWidget : public SLeafWidget
		{
		public:
			SLATE_BEGIN_ARGS(SAgentOverlayWidget) {}
			SLATE_END_ARGS()

			void Construct(const FArguments& InArgs)
			{
				SetCanTick(false);
			}

			virtual FVector2D ComputeDesiredSize(float) const override
			{
				return FVector2D(16.0, 16.0);
			}

			virtual int32 OnPaint(const FPaintArgs& Args, const FGeometry& AllottedGeometry,
				const FSlateRect& MyCullingRect, FSlateWindowElementList& OutDrawElements,
				int32 LayerId, const FWidgetStyle& InWidgetStyle, bool bParentEnabled) const override
			{
				if (!G.bEnabled || !G.bVisible)
				{
					return LayerId;
				}
				const double Now = NowSeconds();
				PruneVisuals(Now);
				int32 Layer = LayerId;

				// Active indicator at the top-center of the primary work area.
				const double BannerW = 340.0;
				const double BannerH = 34.0;
				const double BannerX = (G.PrimaryWorkRect.Min.X + G.PrimaryWorkRect.Max.X) * 0.5 - BannerW * 0.5;
				const double BannerY = G.PrimaryWorkRect.Min.Y + 10.0;
				PaintBox(OutDrawElements, AllottedGeometry, Layer, BannerX, BannerY, BannerW, BannerH,
					FLinearColor(0.03f, 0.05f, 0.08f, 0.82f));
				const float Pulse = 0.65f + 0.35f * FMath::Sin(static_cast<float>(Now) * 5.0f);
				PaintBox(OutDrawElements, AllottedGeometry, Layer + 1, BannerX + 12.0, BannerY + 11.0, 12.0, 12.0,
					FLinearColor(0.10f, 0.95f, 0.62f, Pulse));
				FString BannerText = TEXT("AGENT CONTROLLING");
				if (!G.Label.IsEmpty())
				{
					BannerText += TEXT("  ·  ") + G.Label;
				}
				PaintText(OutDrawElements, AllottedGeometry, Layer + 2, BannerX + 34.0, BannerY + 8.0,
					BannerW - 44.0, 20.0, BannerText, 13.0f, FLinearColor(0.92f, 0.97f, 1.0f, 0.96f));
				Layer += 3;

				// Click/tap ripples.
				for (const FRippleVisual& Ripple : G.Ripples)
				{
					const float Age = static_cast<float>(FMath::Clamp((Now - Ripple.StartTime) / Ripple.Duration, 0.0, 1.0));
					const double Radius = 10.0 + 42.0 * Age;
					const float Alpha = (1.0f - Age) * 0.95f;
					PaintCircle(OutDrawElements, AllottedGeometry, Layer, Ripple.Pos, Radius,
						WithAlpha(Ripple.Color, Alpha), 3.0f);
					PaintCircle(OutDrawElements, AllottedGeometry, Layer, Ripple.Pos,
						FMath::Max(2.0, Radius * 0.55), WithAlpha(Ripple.Color, Alpha * 0.55f), 2.0f);
				}

				// Agent pointer / aim crosshair.
				if (G.bHasPointer)
				{
					const FLinearColor PointerColor(0.20f, 0.92f, 1.0f, 0.95f);
					const double Arm = 18.0;
					PaintLine(OutDrawElements, AllottedGeometry, Layer, G.Pointer + FVector2D(-Arm, 0.0),
						G.Pointer + FVector2D(Arm, 0.0), PointerColor, 2.2f);
					PaintLine(OutDrawElements, AllottedGeometry, Layer, G.Pointer + FVector2D(0.0, -Arm),
						G.Pointer + FVector2D(0.0, Arm), PointerColor, 2.2f);
					PaintCircle(OutDrawElements, AllottedGeometry, Layer, G.Pointer, 11.0, PointerColor, 2.0f);
					PaintCircle(OutDrawElements, AllottedGeometry, Layer, G.Pointer, 2.5, PointerColor, 2.0f);
				}

				// Keycap/HUD tips near the pointer (or bottom-center) with hold progress.
				const TArray<FKeyBox> Boxes = LayoutKeyBoxes(Now);
				for (const FKeyBox& Box : Boxes)
				{
					const float Alpha = static_cast<float>(Box.Alpha);
					PaintBox(OutDrawElements, AllottedGeometry, Layer, Box.X, Box.Y, Box.W, Box.H,
						FLinearColor(0.04f, 0.06f, 0.10f, 0.86f * Alpha));
					PaintBox(OutDrawElements, AllottedGeometry, Layer + 1, Box.X + 2.0, Box.Y + 2.0, Box.W - 4.0, 2.0,
						FLinearColor(0.20f, 0.92f, 1.0f, 0.85f * Alpha));
					PaintText(OutDrawElements, AllottedGeometry, Layer + 2, Box.X + 8.0, Box.Y + 6.0,
						Box.W - 16.0, 20.0, Box.Label, 13.0f,
						FLinearColor(0.94f, 0.98f, 1.0f, Alpha));
					const double BarW = FMath::Max(0.0, Box.W - 16.0);
					PaintBox(OutDrawElements, AllottedGeometry, Layer + 1, Box.X + 8.0, Box.Y + Box.H - 7.0,
						BarW, 3.0, FLinearColor(1.0f, 1.0f, 1.0f, 0.18f * Alpha));
					PaintBox(OutDrawElements, AllottedGeometry, Layer + 2, Box.X + 8.0, Box.Y + Box.H - 7.0,
						BarW * FMath::Clamp(Box.Progress, 0.0, 1.0), 3.0,
						FLinearColor(0.20f, 0.95f, 0.68f, 0.95f * Alpha));
				}
				Layer += 4;
				return Layer;
			}
		};

		void EnsureWindow()
		{
			if (G.Window.IsValid() && FSlateApplication::IsInitialized())
			{
				return;
			}
			if (IsRunningCommandlet() || !FSlateApplication::IsInitialized())
			{
				return;
			}
			int32 Left = 0, Top = 0, Right = 0, Bottom = 0;
			int32 WorkLeft = 0, WorkTop = 0, WorkRight = 0, WorkBottom = 0;
			ReadDisplayMetrics(Left, Top, Right, Bottom, WorkLeft, WorkTop, WorkRight, WorkBottom);
			G.VirtualRect = FIntRect(Left, Top, Right, Bottom);
			G.PrimaryWorkRect = FIntRect(WorkLeft, WorkTop, WorkRight, WorkBottom);
			G.LastDisplayCheck = NowSeconds();
			const double Width = FMath::Max(1, Right - Left);
			const double Height = FMath::Max(1, Bottom - Top);

			TSharedRef<SAgentOverlayWidget> Content = SNew(SAgentOverlayWidget);
			Content->SetVisibility(EVisibility::HitTestInvisible);
			TSharedRef<SWindow> Window = SNew(SWindow)
				.Type(EWindowType::Normal)
				.Title(FText::GetEmpty())
				.SizingRule(ESizingRule::UserSized)
				.AutoCenter(EAutoCenter::None)
				.ScreenPosition(FVector2f(static_cast<float>(Left), static_cast<float>(Top)))
				.ClientSize(FVector2f(static_cast<float>(Width), static_cast<float>(Height)))
				.AdjustInitialSizeAndPositionForDPIScale(false)
				.SaneWindowPlacement(false)
				.SupportsTransparency(EWindowTransparency::PerPixel)
				.InitialOpacity(1.0f)
				.IsTopmostWindow(true)
				.FocusWhenFirstShown(false)
				.ActivationPolicy(EWindowActivationPolicy::Never)
				.UseOSWindowBorder(false)
				.CreateTitleBar(false)
				.HasCloseButton(false)
				.SupportsMaximize(false)
				.SupportsMinimize(false)
				.LayoutBorder(FMargin(0))
				.UserResizeBorder(FMargin(0))
				.Content()
				[
					SNew(SOverlay)
					.Visibility(EVisibility::HitTestInvisible)
					+ SOverlay::Slot()
					[
						Content
					]
				];
			Window->SetAcceptsInput(false);
			G.Window = Window;
			G.OverlayWidget = Content;
			FSlateApplication::Get().AddWindow(Window, false);
			Window->ShowWindow();
			UE_LOG(LogAgentOverlay, Log, TEXT("overlay window created (%dx%d at %d,%d)"),
				static_cast<int32>(Width), static_cast<int32>(Height), Left, Top);
		}

		void ShowWindow()
		{
			EnsureWindow();
			if (G.Window.IsValid() && !G.bVisible)
			{
				G.Window->ShowWindow();
				G.Window->BringToFront(false);
			}
			G.bVisible = G.Window.IsValid();
		}

		void HideInternal()
		{
			if (G.Window.IsValid())
			{
				G.Window->HideWindow();
			}
			G.bVisible = false;
			G.Ripples.Reset();
			G.Keys.Reset();
			G.bHasPointer = false;
			InvalidateOverlay();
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
			ShowWindow();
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
		InvalidateOverlay();
		return true;
	}

	bool IsOverlayWindow(const TSharedPtr<SWindow>& Window)
	{
		return Window.IsValid() && G.Window.IsValid() && Window.Get() == G.Window.Get();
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
		if (G.Window.IsValid())
		{
			G.Window->DestroyWindowImmediately();
			G.Window.Reset();
		}
		G.OverlayWidget.Reset();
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
