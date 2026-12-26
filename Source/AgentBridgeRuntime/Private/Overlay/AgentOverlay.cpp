#include "Overlay/AgentOverlay.h"

#include "Bridge/AgentToolRegistry.h"
#include "Containers/Ticker.h"
#include "Engine/Engine.h"
#include "Engine/GameViewportClient.h"
#include "Engine/World.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/PlatformTime.h"
#include "Layout/Geometry.h"
#include "Misc/DateTime.h"
#include "Rendering/DrawElements.h"
#include "Styling/CoreStyle.h"
#include "Widgets/SLeafWidget.h"
#include "Widgets/SViewport.h"

DEFINE_LOG_CATEGORY_STATIC(LogAgentOverlay, Log, All);

namespace AgentOverlay
{
	namespace
	{
		struct FRippleVisual
		{
			FVector2D Pos = FVector2D::ZeroVector;   // 视口本地像素；bAtCenter 时取视口中心
			bool bAtCenter = false;
			double StartTime = 0.0;
			double Duration = 0.55;
			FLinearColor Color = FLinearColor::White;
		};

		struct FKeyVisual
		{
			FString Label;
			double DownTime = 0.0;
			double UpTime = 0.0;
			double HoldDurationMs = 0.0;
			bool bReleased = false;
		};

		struct FGameOverlayState
		{
			bool bEnabled = true;
			bool bVisible = false;
			bool bHasPointer = false;
			FString Label;
			double LastActivity = 0.0;
			double InactivitySeconds = 6.0;
			TArray<FRippleVisual> Ripples;
			TMap<FString, FKeyVisual> Keys;
			TSharedPtr<SWidget> Widget;
			TWeakObjectPtr<UGameViewportClient> AttachedClient;
			bool bTickerRegistered = false;
		};

		FGameOverlayState G;
		FTSTicker::FDelegateHandle GTickerHandle;

		FEditorOverlayStateFn GEditorStateFn;
		FEditorOverlayConfigureFn GEditorConfigureFn;

		double NowSeconds()
		{
			return FPlatformTime::Seconds();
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

		/** 按键 tips 布局（视口本地坐标）：有指针时贴在指针上方，否则放视口底部居中。 */
		TArray<FKeyBox> LayoutKeyBoxes(double Now, const FVector2D& ViewportSize, const FVector2D& Pointer, bool bHasPointer)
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
			const double CenterX = bHasPointer ? Pointer.X : ViewportSize.X * 0.5;
			const double BaseY = bHasPointer
				? FMath::Max(8.0, Pointer.Y - 96.0)
				: FMath::Max(8.0, ViewportSize.Y - 96.0);
			double X = CenterX - TotalWidth * 0.5;
			X = FMath::Clamp(X, 12.0, FMath::Max(12.0, ViewportSize.X - TotalWidth - 12.0));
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

		// ── Slate 绘制（视口本地坐标） ───────────────────────────────────

		void PaintBox(FSlateWindowElementList& OutDrawElements, const FGeometry& Geometry, int32 Layer,
		              double X, double Y, double WidthPx, double HeightPx, const FLinearColor& Color)
		{
			if (WidthPx <= 0.5 || HeightPx <= 0.5)
			{
				return;
			}
			const FVector2f LocalSize(static_cast<float>(WidthPx), static_cast<float>(HeightPx));
			const FPaintGeometry PaintGeometry = Geometry.ToPaintGeometry(LocalSize, FSlateLayoutTransform(FVector2f(static_cast<float>(X), static_cast<float>(Y))));
			const FSlateBrush* WhiteBrush = FCoreStyle::Get().GetBrush("WhiteBrush");
			if (WhiteBrush != nullptr)
			{
				FSlateDrawElement::MakeBox(OutDrawElements, Layer, PaintGeometry, WhiteBrush, ESlateDrawEffect::None, Color);
			}
		}

		void PaintLine(FSlateWindowElementList& OutDrawElements, const FGeometry& Geometry, int32 Layer,
		               const FVector2D& A, const FVector2D& B, const FLinearColor& Color, float ThicknessPx)
		{
			TArray<FVector2f> Points;
			Points.Add(FVector2f(static_cast<float>(A.X), static_cast<float>(A.Y)));
			Points.Add(FVector2f(static_cast<float>(B.X), static_cast<float>(B.Y)));
			FSlateDrawElement::MakeLines(OutDrawElements, Layer, Geometry.ToPaintGeometry(), Points,
				ESlateDrawEffect::None, Color, true, ThicknessPx);
		}

		void PaintCircle(FSlateWindowElementList& OutDrawElements, const FGeometry& Geometry, int32 Layer,
		                 const FVector2D& Center, double RadiusPx, const FLinearColor& Color, float ThicknessPx)
		{
			if (RadiusPx <= 0.5)
			{
				return;
			}
			TArray<FVector2f> Points;
			constexpr int32 Segments = 28;
			Points.Reserve(Segments + 1);
			for (int32 Index = 0; Index <= Segments; ++Index)
			{
				const double Angle = (2.0 * PI * Index) / Segments;
				Points.Add(FVector2f(
					static_cast<float>(Center.X + RadiusPx * FMath::Cos(Angle)),
					static_cast<float>(Center.Y + RadiusPx * FMath::Sin(Angle))));
			}
			FSlateDrawElement::MakeLines(OutDrawElements, Layer, Geometry.ToPaintGeometry(), Points,
				ESlateDrawEffect::None, Color, true, ThicknessPx);
		}

		void PaintText(FSlateWindowElementList& OutDrawElements, const FGeometry& Geometry, int32 Layer,
		               double X, double Y, double WidthPx, double HeightPx, const FString& Text, float FontSizePx, const FLinearColor& Color)
		{
			const FVector2f LocalSize(static_cast<float>(WidthPx), static_cast<float>(HeightPx));
			const FPaintGeometry PaintGeometry = Geometry.ToPaintGeometry(LocalSize, FSlateLayoutTransform(FVector2f(static_cast<float>(X), static_cast<float>(Y))));
			const FSlateFontInfo Font = FCoreStyle::GetDefaultFontStyle("Bold", FontSizePx);
			FSlateDrawElement::MakeText(OutDrawElements, Layer, PaintGeometry, Text, Font, ESlateDrawEffect::None, Color);
		}

		class SViewportOverlayWidget : public SLeafWidget
		{
		public:
			SLATE_BEGIN_ARGS(SViewportOverlayWidget) {}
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
				const FVector2D ViewportSize = AllottedGeometry.GetLocalSize();
				if (ViewportSize.X < 2.0 || ViewportSize.Y < 2.0)
				{
					return LayerId;
				}
				const FVector2D Center = ViewportSize * 0.5;
				const FVector2D Pointer = Center;
				int32 Layer = LayerId;

				// Active indicator at the top-center of the viewport.
				const double BannerW = 340.0;
				const double BannerH = 34.0;
				const double BannerX = ViewportSize.X * 0.5 - BannerW * 0.5;
				const double BannerY = 10.0;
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
					const FVector2D RipplePos = Ripple.bAtCenter ? Center : Ripple.Pos;
					PaintCircle(OutDrawElements, AllottedGeometry, Layer, RipplePos, Radius,
						WithAlpha(Ripple.Color, Alpha), 3.0f);
					PaintCircle(OutDrawElements, AllottedGeometry, Layer, RipplePos,
						FMath::Max(2.0, Radius * 0.55), WithAlpha(Ripple.Color, Alpha * 0.55f), 2.0f);
				}

				// Agent pointer / aim crosshair（控制器输入没有屏幕指针，锚在视口中心）。
				if (G.bHasPointer)
				{
					const FLinearColor PointerColor(0.20f, 0.92f, 1.0f, 0.95f);
					const double Arm = 18.0;
					PaintLine(OutDrawElements, AllottedGeometry, Layer, Pointer + FVector2D(-Arm, 0.0),
						Pointer + FVector2D(Arm, 0.0), PointerColor, 2.2f);
					PaintLine(OutDrawElements, AllottedGeometry, Layer, Pointer + FVector2D(0.0, -Arm),
						Pointer + FVector2D(0.0, Arm), PointerColor, 2.2f);
					PaintCircle(OutDrawElements, AllottedGeometry, Layer, Pointer, 11.0, PointerColor, 2.0f);
					PaintCircle(OutDrawElements, AllottedGeometry, Layer, Pointer, 2.5, PointerColor, 2.0f);
				}

				// Keycap/HUD tips near the pointer (or bottom-center) with hold progress.
				const TArray<FKeyBox> Boxes = LayoutKeyBoxes(Now, ViewportSize, Pointer, G.bHasPointer);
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

		// ── 视口挂载 / 状态机 ─────────────────────────────────────────

		/** 当前正在运行的游戏视口（PIE 或独立游戏）；PIE 与 -game 都由 UGameViewportClient 提供。 */
		UGameViewportClient* ResolveGameViewportClient()
		{
			if (GEngine != nullptr)
			{
				// 先取 PIE / Game 世界自己的 GameViewportClient：内嵌 PIE、New Editor Window 的独立 PIE
				// 窗口、独立运行/打包游戏都走 World->GetGameViewport()；多客户端 PIE 时
				// GEngine->GameViewport 可能指向别的客户端，只作兜底。
				for (const FWorldContext& Context : GEngine->GetWorldContexts())
				{
					if ((Context.WorldType == EWorldType::PIE || Context.WorldType == EWorldType::Game) && Context.World() != nullptr)
					{
						if (UGameViewportClient* Client = Context.World()->GetGameViewport())
						{
							if (Client->GetGameViewportWidget().IsValid())
							{
								return Client;
							}
						}
					}
				}
				if (UGameViewportClient* Client = GEngine->GameViewport)
				{
					if (Client->GetGameViewportWidget().IsValid())
					{
						return Client;
					}
				}
			}
			return nullptr;
		}

		void DetachWidget()
		{
			if (G.Widget.IsValid())
			{
				if (UGameViewportClient* Client = G.AttachedClient.Get())
				{
					Client->RemoveViewportWidgetContent(G.Widget.ToSharedRef());
				}
				G.Widget.Reset();
			}
			G.AttachedClient.Reset();
		}

		bool EnsureAttached()
		{
			UGameViewportClient* Client = ResolveGameViewportClient();
			if (Client == nullptr)
			{
				return false;
			}
			if (G.Widget.IsValid() && G.AttachedClient.Get() == Client)
			{
				return true;
			}
			DetachWidget();
			TSharedRef<SViewportOverlayWidget> Widget = SNew(SViewportOverlayWidget);
			Widget->SetVisibility(EVisibility::HitTestInvisible);
			Client->AddViewportWidgetContent(Widget, 10000);
			G.Widget = Widget;
			G.AttachedClient = Client;
			return true;
		}

		void InvalidateWidget()
		{
			if (G.Widget.IsValid())
			{
				G.Widget->Invalidate(EInvalidateWidgetReason::Paint);
			}
		}

		void HideInternal()
		{
			DetachWidget();
			G.bVisible = false;
			G.Ripples.Reset();
			G.Keys.Reset();
			G.bHasPointer = false;
		}

		void ShowInternal()
		{
			if (!G.bEnabled)
			{
				return;
			}
			G.LastActivity = NowSeconds();
			if (EnsureAttached())
			{
				G.bVisible = true;
			}
			InvalidateWidget();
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

		void AddCenterRipple(const FLinearColor& Color)
		{
			FRippleVisual Ripple;
			Ripple.bAtCenter = true;
			Ripple.StartTime = NowSeconds();
			Ripple.Color = Color;
			G.Ripples.Add(Ripple);
		}

		// ── 软件合成（截图 include_overlay） ─────────────────────────────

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

		TSharedPtr<FJsonObject> BuildViewportStateJson()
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
			Data->SetStringField(TEXT("lastActivityUtc"), G.LastActivity > 0.0 ? FDateTime::UtcNow().ToIso8601() : FString());
			Data->SetNumberField(TEXT("secondsSinceActivity"), G.LastActivity > 0.0 ? Now - G.LastActivity : -1.0);
			if (G.bHasPointer && G.Widget.IsValid())
			{
				const FVector2D LocalSize = G.Widget->GetTickSpaceGeometry().GetLocalSize();
				TSharedPtr<FJsonObject> Pointer = MakeShared<FJsonObject>();
				Pointer->SetNumberField(TEXT("x"), LocalSize.X * 0.5);
				Pointer->SetNumberField(TEXT("y"), LocalSize.Y * 0.5);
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
			Rect->SetNumberField(TEXT("width"), G.Widget.IsValid() ? G.Widget->GetTickSpaceGeometry().GetLocalSize().X : 0.0);
			Rect->SetNumberField(TEXT("height"), G.Widget.IsValid() ? G.Widget->GetTickSpaceGeometry().GetLocalSize().Y : 0.0);
			Data->SetObjectField(TEXT("viewportRect"), Rect);
			// 视口内 Slate widget：没有 OS 窗口级置顶/透明，HitTestInvisible 让输入穿透到游戏画面。
			Data->SetBoolField(TEXT("topmost"), false);
			Data->SetBoolField(TEXT("clickThrough"), true);
			return Data;
		}

		bool ToolOverlayState(const TSharedPtr<FJsonObject>& Args, AgentTools::FToolContext& Ctx,
		                      TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			TSharedPtr<FJsonObject> Viewport = BuildViewportStateJson();
			TSharedPtr<FJsonObject> Desktop;
			if (GEditorStateFn)
			{
				Desktop = GEditorStateFn();
			}
			// 顶层字段保持旧语义：有编辑器桌面 overlay 时以它为准（编辑器宿主），否则以视口 overlay 为准。
			const TSharedPtr<FJsonObject>& Primary = Desktop.IsValid() ? Desktop : Viewport;
			OutData->SetBoolField(TEXT("available"), !IsRunningCommandlet());
			for (const auto& Pair : Primary->Values)
			{
				if (Pair.Key != TEXT("available"))
				{
					OutData->SetField(Pair.Key, Pair.Value);
				}
			}
			OutData->SetObjectField(TEXT("viewport"), Viewport);
			if (Desktop.IsValid())
			{
				OutData->SetObjectField(TEXT("desktop"), Desktop);
			}
			return true;
		}

		bool ToolOverlayConfigure(const TSharedPtr<FJsonObject>& Args, AgentTools::FToolContext& Ctx,
		                          TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			bool bSetEnabled = false;
			bool bEnabled = true;
			bool bSetInactivity = false;
			double Seconds = 0.0;
			if (Args.IsValid())
			{
				bSetEnabled = Args->TryGetBoolField(TEXT("enabled"), bEnabled);
				bSetInactivity = Args->TryGetNumberField(TEXT("inactivity_seconds"), Seconds);
			}
			if (!bSetEnabled && !bSetInactivity)
			{
				OutError = TEXT("overlay_configure 需要 enabled 或 inactivity_seconds 之一");
				return false;
			}
			if (bSetEnabled)
			{
				SetEnabled(bEnabled);
			}
			if (bSetInactivity)
			{
				SetInactivitySeconds(Seconds);
			}
			if (GEditorConfigureFn)
			{
				GEditorConfigureFn(bSetEnabled, bEnabled, bSetInactivity, Seconds);
			}
			return ToolOverlayState(Args, Ctx, OutData, OutError);
		}

		bool Tick(float DeltaSeconds)
		{
			if (!G.bEnabled || !G.bVisible)
			{
				return true;
			}
			UGameViewportClient* Client = G.AttachedClient.Get();
			const TSharedPtr<SViewport> ViewportWidget = Client ? Client->GetGameViewportWidget() : nullptr;
			if (Client == nullptr || !ViewportWidget.IsValid() || Client->GetWorld() == nullptr)
			{
				// PIE 世界被销毁（用户手动停止等）：静默收尾。
				HideInternal();
				return true;
			}
			const double Now = NowSeconds();
			PruneVisuals(Now);
			if (G.InactivitySeconds > 0.0 && Now - G.LastActivity >= G.InactivitySeconds)
			{
				HideInternal();
				return true;
			}
			InvalidateWidget();
			return true;
		}
	}

	void RegisterTools(FName Owner)
	{
		AgentTools::RegisterTool(Owner, TEXT("overlay_state"), &ToolOverlayState);
		AgentTools::RegisterTool(Owner, TEXT("overlay_configure"), &ToolOverlayConfigure);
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
			return Tick(DeltaSeconds);
		}));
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
	}

	void NotifyGameAction(const FString& Action, const FString& KeyName, double DurationMs)
	{
		if (!G.bEnabled)
		{
			return;
		}
		ShowInternal();
		auto AddMouseRipple = [&]()
		{
			if (IsMouseKey(KeyName))
			{
				AddCenterRipple(FLinearColor(0.20f, 0.92f, 1.0f, 1.0f));
			}
		};
		if (Action == TEXT("key_down"))
		{
			G.bHasPointer = true;
			KeyDownInternal(KeyName, 0.0);
			AddMouseRipple();
			InvalidateWidget();
			return;
		}
		if (Action == TEXT("key_up"))
		{
			G.bHasPointer = true;
			KeyUpInternal(KeyName);
			InvalidateWidget();
			return;
		}
		if (Action == TEXT("tap") || Action == TEXT("hold"))
		{
			G.bHasPointer = true;
			KeyDownInternal(KeyName, DurationMs > 0.0 ? DurationMs : 80.0);
			AddMouseRipple();
			InvalidateWidget();
			return;
		}
		if (Action == TEXT("release_all"))
		{
			G.bHasPointer = true;
			for (auto& Pair : G.Keys)
			{
				if (!Pair.Value.bReleased)
				{
					Pair.Value.UpTime = NowSeconds();
					Pair.Value.bReleased = true;
				}
			}
			InvalidateWidget();
			return;
		}
		// look_delta / look_at / teleport：显示对准/光标标记（锚在视口中心）。
		G.bHasPointer = true;
		InvalidateWidget();
	}

	void NotifyGameKeyUp(const FString& KeyName)
	{
		if (!G.bEnabled)
		{
			return;
		}
		G.LastActivity = NowSeconds();
		KeyUpInternal(KeyName);
		InvalidateWidget();
	}

	void NotifyGameStopped()
	{
		HideInternal();
	}

	TSharedPtr<FJsonObject> ViewportStateJson()
	{
		return BuildViewportStateJson();
	}

	bool IsEnabled()
	{
		return G.bEnabled;
	}

	void SetEnabled(bool bEnabled)
	{
		G.bEnabled = bEnabled;
		if (!bEnabled)
		{
			HideInternal();
		}
	}

	void SetInactivitySeconds(double Seconds)
	{
		G.InactivitySeconds = FMath::Clamp(Seconds, 0.5, 120.0);
	}

	void CompositeViewportHudIntoPixels(TArray<FColor>& Pixels, FIntPoint Size, const FVector2D& ViewportSize, const FIntRect& Crop)
	{
		if (!G.bEnabled || !G.bVisible || Size.X <= 0 || Size.Y <= 0 || Pixels.Num() < Size.X * Size.Y)
		{
			return;
		}
		if (ViewportSize.X < 2.0 || ViewportSize.Y < 2.0)
		{
			return;
		}
		const double Now = NowSeconds();
		PruneVisuals(Now);
		const FIntRect ScreenRect = Crop.IsEmpty()
			? FIntRect(0, 0, FMath::RoundToInt(ViewportSize.X), FMath::RoundToInt(ViewportSize.Y))
			: Crop;
		const FVector2D Center = ViewportSize * 0.5;
		const FVector2D Pointer = Center;

		const double BannerW = 340.0;
		const double BannerH = 34.0;
		const double BannerX = ViewportSize.X * 0.5 - BannerW * 0.5;
		const double BannerY = 10.0;
		DrawCompositeBox(Pixels, Size, ScreenRect, BannerX, BannerY, BannerW, BannerH,
			FLinearColor(0.03f, 0.05f, 0.08f, 0.82f));
		DrawCompositeBox(Pixels, Size, ScreenRect, BannerX + 12.0, BannerY + 11.0, 12.0, 12.0,
			FLinearColor(0.10f, 0.95f, 0.62f, 0.95f));
		for (const FRippleVisual& Ripple : G.Ripples)
		{
			const float Age = static_cast<float>(FMath::Clamp((Now - Ripple.StartTime) / Ripple.Duration, 0.0, 1.0));
			const double Radius = 10.0 + 42.0 * Age;
			const float Alpha = (1.0f - Age) * 0.95f;
			const FVector2D RipplePos = Ripple.bAtCenter ? Center : Ripple.Pos;
			constexpr int32 Segments = 24;
			FVector2D Previous;
			for (int32 Index = 0; Index <= Segments; ++Index)
			{
				const double Angle = 2.0 * PI * Index / Segments;
				const FVector2D Point = RipplePos + FVector2D(FMath::Cos(Angle), FMath::Sin(Angle)) * Radius;
				if (Index > 0)
				{
					DrawCompositeLine(Pixels, Size, ScreenRect, Previous, Point, WithAlpha(Ripple.Color, Alpha), 2);
				}
				Previous = Point;
			}
		}
		if (G.bHasPointer)
		{
			const FLinearColor PointerColor(0.20f, 0.92f, 1.0f, 0.95f);
			DrawCompositeLine(Pixels, Size, ScreenRect, Pointer + FVector2D(-18.0, 0.0),
				Pointer + FVector2D(18.0, 0.0), PointerColor, 2);
			DrawCompositeLine(Pixels, Size, ScreenRect, Pointer + FVector2D(0.0, -18.0),
				Pointer + FVector2D(0.0, 18.0), PointerColor, 2);
			DrawCompositeBox(Pixels, Size, ScreenRect, Pointer.X - 3.0, Pointer.Y - 3.0, 6.0, 6.0, PointerColor);
		}
		for (const FKeyBox& Box : LayoutKeyBoxes(Now, ViewportSize, Pointer, G.bHasPointer))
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

	void SetEditorOverlayHooks(FName Owner, FEditorOverlayStateFn StateFn, FEditorOverlayConfigureFn ConfigureFn)
	{
		GEditorStateFn = MoveTemp(StateFn);
		GEditorConfigureFn = MoveTemp(ConfigureFn);
	}

	void ClearEditorOverlayHooks(FName Owner)
	{
		GEditorStateFn = nullptr;
		GEditorConfigureFn = nullptr;
	}
}
