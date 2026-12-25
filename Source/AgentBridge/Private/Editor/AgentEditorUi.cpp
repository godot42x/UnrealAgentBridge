#include "Editor/AgentEditorUi.h"

#include "Editor/AgentOverlay.h"
#include "Containers/Ticker.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Docking/TabManager.h"
#include "GenericPlatform/GenericWindow.h"
#include "Input/Events.h"
#include "InputCoreTypes.h"
#include "ImageUtils.h"
#include "LevelEditor.h"
#include "Layout/WidgetPath.h"
#include "GenericPlatform/GenericApplication.h"
#include "Misc/FileHelper.h"
#include "Misc/OutputDevice.h"
#include "Misc/Paths.h"
#include "Widgets/Input/SEditableText.h"
#include "Widgets/Text/STextBlock.h"
#include "Widgets/SWindow.h"

DEFINE_LOG_CATEGORY_STATIC(LogAgentEditorUi, Log, All);

namespace AgentEditorUi
{
	namespace
	{
		/** 只收文本的输出设备：把控制台命令自己写出的内容抓回来，不污染全局日志。 */
		struct FCaptureDevice : public FOutputDevice
		{
			FString Text;

			virtual void Serialize(const TCHAR* V, ELogVerbosity::Type /*Verbosity*/, const FName& /*Category*/) override
			{
				if (V && *V)
				{
					Text += V;
					Text += TEXT("\n");
				}
			}
		};

		FKey ResolveKey(const FString& Name)
		{
			// 允许传 "Enter" / "LeftMouseButton" / "A" 这类 FKey 名，也允许单字符
			// 注意这里必须写成 `FKey Key = FKey(...)`：直接 `FKey Key(FName(*Name))`
			// 会被解析成函数声明（most vexing parse），错误信息会指向 .IsValid()
			const FKey Key = FKey(FName(*Name));
			if (Key.IsValid())
			{
				return Key;
			}
			if (Name.Len() == 1)
			{
				const TCHAR Ch = FChar::ToUpper(Name[0]);
				return FKey(FName(*FString::Chr(Ch)));
			}
			return FKey();
		}

		/** 找出屏幕坐标下最顶层的 SWindow（数组末尾是最后创建=最上层）。 */
		TSharedPtr<SWindow> WindowAt(const FVector2D& Pos)
		{
			const TArray<TSharedRef<SWindow>> Windows = FSlateApplication::Get().GetInteractiveTopLevelWindows();
			TSharedPtr<SWindow> Hit;

			for (const TSharedRef<SWindow>& Window : Windows)
			{
				if (!Window->IsVisible())
				{
					continue;
				}
				const FSlateRect Rect = Window->GetRectInScreen();
				if (Rect.ContainsPoint(FVector2f(Pos)))
				{
					Hit = Window; // 继续往后找，越晚创建的越靠上
				}
			}
			return Hit;
		}

		FKey MouseButtonKey(const FString& Button)
		{
			if (Button.Equals(TEXT("right"), ESearchCase::IgnoreCase))
			{
				return EKeys::RightMouseButton;
			}
			if (Button.Equals(TEXT("middle"), ESearchCase::IgnoreCase))
			{
				return EKeys::MiddleMouseButton;
			}
			return EKeys::LeftMouseButton;
		}

		/** 当前激活窗口；如果激活的是 AgentBridge overlay（无输入窗口），退回到最后创建的可见非 overlay 窗口。 */
		TSharedPtr<SWindow> ActiveNonOverlayWindow()
		{
			FSlateApplication& Slate = FSlateApplication::Get();
			TSharedPtr<SWindow> Active = Slate.GetActiveTopLevelWindow();
			if (Active.IsValid() && !AgentOverlay::IsOverlayWindow(Active))
			{
				return Active;
			}
			const TArray<TSharedRef<SWindow>> Windows = Slate.GetTopLevelWindows();
			TSharedPtr<SWindow> Best;
			double BestArea = -1.0;
			for (const TSharedRef<SWindow>& CandidateRef : Windows)
			{
				TSharedPtr<SWindow> Window = CandidateRef;
				if (!Window.IsValid() || !Window->IsVisible() || AgentOverlay::IsOverlayWindow(Window))
				{
					continue;
				}
				const FVector2D Size = Window->GetSizeInScreen();
				const double Area = FMath::Max(0.0, Size.X) * FMath::Max(0.0, Size.Y);
				// Prefer the largest visible non-overlay window (the editor main frame)
				// when the overlay was the last active top-level window.
				if (Area > BestArea)
				{
					Best = Window;
					BestArea = Area;
				}
			}
			return Best;
		}

		/** 按标题子串找顶层窗口；空串 = 当前激活窗口。找不到返回 nullptr。 */
		TSharedPtr<SWindow> FindWindowByTitle(const FString& TitleContains)
		{
			if (TitleContains.IsEmpty())
			{
				return ActiveNonOverlayWindow();
			}
			// 从后往前找：越晚创建越靠上，同名时命中用户当前看到的那个
			const TArray<TSharedRef<SWindow>> Windows = FSlateApplication::Get().GetTopLevelWindows();
			for (int32 Index = Windows.Num() - 1; Index >= 0; --Index)
			{
				if (Windows[Index]->IsVisible() && Windows[Index]->GetTitle().ToString().Contains(TitleContains))
				{
					return Windows[Index];
				}
			}
			return nullptr;
		}

		/**
		 * 控件自带的文字。用类型名 + static_cast 而不是 dynamic_cast：
		 * 引擎默认关 RTTI，而且 Slate 控件大多没有虚析构之外的多态需求。
		 */
		FString WidgetText(const SWidget& Widget)
		{
			const FString Type = Widget.GetTypeAsString();
			if (Type == TEXT("STextBlock"))
			{
				return static_cast<const STextBlock&>(Widget).GetText().ToString();
			}
			if (Type == TEXT("SEditableText"))
			{
				return static_cast<const SEditableText&>(Widget).GetText().ToString();
			}
			return FString();
		}

		AgentEditorUi::FWidgetNodeInfo DescribeWidget(const TSharedRef<const SWidget>& Widget, const FString& Path, int32 Depth)
		{
			AgentEditorUi::FWidgetNodeInfo Info;
			Info.Path = Path;
			Info.Type = Widget->GetTypeAsString();
			Info.Text = WidgetText(Widget.Get());
			Info.bVisible = Widget->GetVisibility().IsVisible();
			Info.Depth = Depth;

			// 用 TickSpace 而不是 Cached：编辑器面板经常"还没画过"，Cached 会是零矩形
			const FGeometry& Geometry = Widget->GetTickSpaceGeometry();
			const UE::Slate::FDeprecateVector2DResult Pos = Geometry.GetAbsolutePosition();
			const UE::Slate::FDeprecateVector2DResult Size = Geometry.GetAbsoluteSize();
			Info.AbsPos = FVector2D(Pos.X, Pos.Y);
			Info.Size = FVector2D(Size.X, Size.Y);
			return Info;
		}

		void WalkWidgets(const TSharedRef<const SWidget>& Widget, const FString& Path, int32 Depth,
		                 int32 MaxDepth, int32 MaxNodes, const FString& Filter,
		                 TArray<AgentEditorUi::FWidgetNodeInfo>& Out, bool& bOutTruncated)
		{
			if (Out.Num() >= MaxNodes)
			{
				bOutTruncated = true;
				return;
			}

			const AgentEditorUi::FWidgetNodeInfo Info = DescribeWidget(Widget, Path, Depth);
			const bool bMatch = Filter.IsEmpty()
				|| Info.Text.Contains(Filter, ESearchCase::IgnoreCase)
				|| Info.Type.Contains(Filter, ESearchCase::IgnoreCase);
			if (bMatch)
			{
				Out.Add(Info);
			}

			if (Depth >= MaxDepth)
			{
				return;
			}

			const FChildren* Children = const_cast<SWidget&>(Widget.Get()).GetChildren();
			if (Children == nullptr)
			{
				return;
			}
			for (int32 Index = 0; Index < Children->Num(); ++Index)
			{
				if (Out.Num() >= MaxNodes)
				{
					bOutTruncated = true;
					return;
				}
				WalkWidgets(Children->GetChildAt(Index), FString::Printf(TEXT("%s/%d"), *Path, Index), Depth + 1,
				            MaxDepth, MaxNodes, Filter, Out, bOutTruncated);
			}
		}
	}

	bool DumpWidgets(const FString& TitleContains, int32 MaxDepth, int32 MaxNodes, const FString& Filter,
	                 TArray<FWidgetNodeInfo>& OutNodes, bool& bOutTruncated, FString& OutError)
	{
		if (!IsEditorAvailable(OutError))
		{
			return false;
		}

		TSharedPtr<SWindow> Window = FindWindowByTitle(TitleContains);
		if (!Window.IsValid())
		{
			OutError = TitleContains.IsEmpty()
				? TEXT("没有激活的顶层窗口（编辑器可能已最小化）")
				: FString::Printf(TEXT("找不到标题包含[%s]的可见窗口"), *TitleContains);
			return false;
		}
		const TSharedRef<const SWidget> Root = Window->GetContent();
		// MaxDepth<=0 = 不限深度（仍受 MaxNodes 兜底）；默认给 32 是因为编辑器到叶子普遍 30~40 层，
		// 给浅了只会看到外壳，很容易误判成"这个面板不存在"
		const int32 DepthLimit = MaxDepth > 0 ? MaxDepth : MAX_int32;
		const int32 NodeLimit = MaxNodes > 0 ? MaxNodes : 1500;

		bOutTruncated = false;
		OutNodes.Reset();
		WalkWidgets(Root, TEXT("0"), 0, DepthLimit, NodeLimit, Filter, OutNodes,
		            bOutTruncated);
		return true;
	}

	bool HitTestWidgets(const FString& TitleContains, const FVector2D& ScreenPos,
	                    TArray<FWidgetNodeInfo>& OutNodes, FString& OutError)
	{
		if (!IsEditorAvailable(OutError))
		{
			return false;
		}

		FSlateApplication& Slate = FSlateApplication::Get();
		const TArray<TSharedRef<SWindow>> Windows = Slate.GetInteractiveTopLevelWindows();

		FWidgetPath Path;
		if (!TitleContains.IsEmpty())
		{
			TSharedPtr<SWindow> Window = FindWindowByTitle(TitleContains);
			if (!Window.IsValid())
			{
				OutError = FString::Printf(TEXT("找不到标题包含[%s]的可见窗口"), *TitleContains);
				return false;
			}
			Path = Slate.LocateWindowUnderMouse(ScreenPos, {Window.ToSharedRef()});
		}
		else
		{
			Path = Slate.LocateWindowUnderMouse(ScreenPos, Windows);
		}

		if (!Path.IsValid() || Path.Widgets.Num() == 0)
		{
			OutError = TEXT("该坐标下没有控件（窗口外，或这一层是纯绘制无命中区）");
			return false;
		}

		OutNodes.Reset();
		// 从最深（最上层）往回走：调用方最关心"这一点到底会点到谁"
		for (int32 Index = Path.Widgets.Num() - 1; Index >= 0; --Index)
		{
			const FArrangedWidget& Arranged = Path.Widgets[Index];
			OutNodes.Add(DescribeWidget(Arranged.Widget, FString::Printf(TEXT("#%d"), Index),
			                            Path.Widgets.Num() - 1 - Index));
		}
		return true;
	}

	bool FindWidgetRect(const FString& TitleContains, const FString& TextContains, FIntRect& OutWindowLocalRect,
	                    FString& OutWidgetType, FString& OutWidgetText, FString& OutError)
	{
		if (TextContains.IsEmpty())
		{
			OutError = TEXT("needle 为空：要找控件的文字片段");
			return false;
		}
		if (!IsEditorAvailable(OutError))
		{
			return false;
		}

		TSharedPtr<SWindow> Window = FindWindowByTitle(TitleContains);
		if (!Window.IsValid())
		{
			OutError = TEXT("找不到目标窗口");
			return false;
		}

		struct FSearch
		{
			static bool Find(const TSharedRef<const SWidget>& Widget, const FString& Needle, FIntRect& OutRect,
			                 FString& OutType, FString& OutText, const FVector2D& WindowOrigin, int32 Depth)
			{
				// 深度别卡太死：Details 面板里的分组标题在第 30 层开外，
				// 24 层会得出"窗口里没有这个控件"的假结论
				if (Depth > 96)
				{
					return false;
				}
				const FString Text = WidgetText(Widget.Get());
				const FString Type = Widget->GetTypeAsString();
				const bool bHit = (!Text.IsEmpty() && Text.Contains(Needle, ESearchCase::IgnoreCase))
					|| Type.Contains(Needle, ESearchCase::IgnoreCase);
				if (bHit)
				{
					// 文字控件本身的矩形才是调用方想要的（父级容器往往是整行/整列）
					const FGeometry& Geometry = Widget->GetTickSpaceGeometry();
					const UE::Slate::FDeprecateVector2DResult Pos = Geometry.GetAbsolutePosition();
					const UE::Slate::FDeprecateVector2DResult Size = Geometry.GetAbsoluteSize();
					const int32 X = FMath::RoundToInt(Pos.X - WindowOrigin.X);
					const int32 Y = FMath::RoundToInt(Pos.Y - WindowOrigin.Y);
					OutRect = FIntRect(X, Y, X + FMath::RoundToInt(Size.X), Y + FMath::RoundToInt(Size.Y));
					OutType = Type;
					OutText = Text;
					return true;
				}

				const FChildren* Children = const_cast<SWidget&>(Widget.Get()).GetChildren();
				if (Children == nullptr)
				{
					return false;
				}
				for (int32 Index = 0; Index < Children->Num(); ++Index)
				{
					if (Find(Children->GetChildAt(Index), Needle, OutRect, OutType, OutText, WindowOrigin, Depth + 1))
					{
						return true;
					}
				}
				return false;
			}
		};

		const FVector2D Origin = Window->GetPositionInScreen();
		if (!FSearch::Find(Window->GetContent(), TextContains, OutWindowLocalRect, OutWidgetType,
		                   OutWidgetText, Origin, 0))
		{
			OutError = FString::Printf(TEXT("窗口里没有文字或类型包含[%s]的控件"), *TextContains);
			return false;
		}
		return true;
	}

	bool FitWindowToWorkArea(const FString& TitleContains, bool bBringToFront, FString& OutError)
	{
		if (!IsEditorAvailable(OutError))
		{
			return false;
		}

		TSharedPtr<SWindow> Window = FindWindowByTitle(TitleContains);
		if (!Window.IsValid())
		{
			OutError = TEXT("找不到目标窗口");
			return false;
		}

		FDisplayMetrics Metrics;
		FDisplayMetrics::RebuildDisplayMetrics(Metrics);
		const FPlatformRect& Work = Metrics.PrimaryDisplayWorkAreaRect;

		// Slate 的尺寸是"应用单位"，物理像素要先除 ApplicationScale（120% 缩放下就是 /1.2）
		const float Scale = FSlateApplication::Get().GetApplicationScale();
		if (Scale <= 0.f)
		{
			OutError = TEXT("ApplicationScale 异常");
			return false;
		}

		constexpr double Margin = 8.0;
		const double WidthPx = static_cast<double>(Work.Right - Work.Left) - Margin * 2.0;
		const double HeightPx = static_cast<double>(Work.Bottom - Work.Top) - Margin * 2.0;
		if (WidthPx < 320.0 || HeightPx < 240.0)
		{
			OutError = TEXT("工作区太小，拒绝调整");
			return false;
		}

		Window->Resize(FVector2D(WidthPx / Scale, HeightPx / Scale));
		Window->MoveWindowTo(FVector2D((Work.Left + Margin) / Scale, (Work.Top + Margin) / Scale));
		if (bBringToFront)
		{
			Window->BringToFront(true);
		}
		return true;
	}

	bool BringWindowToFront(const FString& TitleContains, FString& OutError)
	{
		if (!IsEditorAvailable(OutError))
		{
			return false;
		}
		TSharedPtr<SWindow> Window = FindWindowByTitle(TitleContains);
		if (!Window.IsValid())
		{
			OutError = TEXT("找不到目标窗口");
			return false;
		}
		Window->BringToFront(true);
		return true;
	}

	bool IsEditorAvailable(FString& OutError)
	{
		if (IsRunningCommandlet() || !GIsEditor)
		{
			OutError = TEXT("当前宿主不是编辑器（commandlet 下没有 Slate 界面）");
			return false;
		}
		if (!FSlateApplication::IsInitialized())
		{
			OutError = TEXT("Slate 尚未初始化");
			return false;
		}
		return true;
	}

	bool ExecConsole(const FString& Command, FString& OutOutput, FString& OutError)
	{
		if (Command.IsEmpty())
		{
			OutError = TEXT("cmd 为空");
			return false;
		}
		if (!GEngine)
		{
			OutError = TEXT("GEngine 不存在");
			return false;
		}

		UWorld* World = nullptr;
		if (GEditor)
		{
			World = GEditor->GetEditorWorldContext().World();
		}

		FCaptureDevice Capture;
		const bool bHandled = GEngine->Exec(World, *Command, Capture);
		OutOutput = Capture.Text;
		if (!bHandled)
		{
			// 命令没被任何 exec 认领：UE 本身不报错，这里必须说出来，
			// 否则"敲了没反应"会被误当成"执行失败"
			OutError = FString::Printf(TEXT("没有 exec 认领这条命令：%s"), *Command);
			return false;
		}
		return true;
	}

	bool OpenTab(const FString& TabName, FString& OutError)
	{
		if (!IsEditorAvailable(OutError))
		{
			return false;
		}
		if (TabName.IsEmpty())
		{
			OutError = TEXT("tab 为空");
			return false;
		}

		const FTabId TabId = FTabId(FName(*TabName));

		// 关卡编辑器里的面板（道具刷新、World Settings、Details…）都挂在它的 TabManager 上；
		// 先走这里，避免全局 TabManager 找不到而误判"面板不存在"
		if (FModuleManager::Get().IsModuleLoaded(TEXT("LevelEditor")))
		{
			FLevelEditorModule& LevelEditorModule = FModuleManager::GetModuleChecked<FLevelEditorModule>(TEXT("LevelEditor"));
			if (TSharedPtr<FTabManager> TabManager = LevelEditorModule.GetLevelEditorTabManager())
			{
				if (TabManager->TryInvokeTab(TabId).IsValid())
				{
					return true;
				}
			}
		}

		if (FGlobalTabmanager::Get()->TryInvokeTab(TabId).IsValid())
		{
			return true;
		}

		OutError = FString::Printf(TEXT("找不到标签页：%s（可能是注册名写错，或该面板未注册）"), *TabName);
		return false;
	}

	bool MouseClick(const FVector2D& Pos, const FString& Button, bool bDown, FString& OutError)
	{
		if (!IsEditorAvailable(OutError))
		{
			return false;
		}

		FSlateApplication& Slate = FSlateApplication::Get();
		const TSharedPtr<SWindow> Window = WindowAt(Pos);
		if (!Window.IsValid())
		{
			OutError = FString::Printf(TEXT("坐标 (%.0f, %.0f) 不在任何 Slate 窗口内"), Pos.X, Pos.Y);
			return false;
		}

		const FKey MouseKey = MouseButtonKey(Button);
		const FVector2D Last = Pos - FVector2D(1.0, 0.0); // 让 CursorDelta 非零但很小
		TSet<FKey> Pressed;
		if (bDown)
		{
			Pressed.Add(MouseKey);
		}

		const FPointerEvent Event(0u, 0u, Pos, Last, Pressed, MouseKey, 0.f, FModifierKeysState());

		if (bDown)
		{
			Slate.ProcessMouseButtonDownEvent(Window->GetNativeWindow(), Event);
		}
		else
		{
			Slate.ProcessMouseButtonUpEvent(Event);
		}
		AgentOverlay::NotifyMouseButton(Pos, Button, bDown);
		return true;
	}

	bool MouseWheel(const FVector2D& Pos, float Delta, FString& OutError)
	{
		if (!IsEditorAvailable(OutError))
		{
			return false;
		}
		if (FMath::IsNearlyZero(Delta))
		{
			OutError = TEXT("delta 为 0");
			return false;
		}

		FSlateApplication::Get().OnMouseWheel(Delta, Pos);
		AgentOverlay::NotifyWheel(Pos, Delta);
		return true;
	}

	bool PressKey(const FString& KeyName, FString& OutError)
	{
		if (!IsEditorAvailable(OutError))
		{
			return false;
		}

		const FKey Key = ResolveKey(KeyName);
		if (!Key.IsValid())
		{
			OutError = FString::Printf(TEXT("无法解析按键：%s"), *KeyName);
			return false;
		}

		FSlateApplication& Slate = FSlateApplication::Get();
		const FKeyEvent KeyDown(Key, FModifierKeysState(), uint32(0), false, uint32(0), uint32(0));
		Slate.ProcessKeyDownEvent(KeyDown);
		AgentOverlay::NotifyKeyDown(KeyName, 80.0);
		const FKeyEvent KeyUp(Key, FModifierKeysState(), uint32(0), false, uint32(0), uint32(0));
		Slate.ProcessKeyUpEvent(KeyUp);
		AgentOverlay::NotifyKeyUp(KeyName);
		return true;
	}

	bool TypeText(const FString& Text, FString& OutError)
	{
		if (!IsEditorAvailable(OutError))
		{
			return false;
		}

		FSlateApplication& Slate = FSlateApplication::Get();
		for (int32 Index = 0; Index < Text.Len(); ++Index)
		{
			const TCHAR Ch = Text[Index];
			if (Ch == TEXT('\n') || Ch == TEXT('\r'))
			{
				const FKeyEvent Enter(ResolveKey(TEXT("Enter")), FModifierKeysState(), uint32(0), false, uint32(0), uint32(0));
				Slate.ProcessKeyDownEvent(Enter);
				Slate.ProcessKeyUpEvent(Enter);
				continue;
			}
			const FCharacterEvent CharEvent(Ch, FModifierKeysState(), uint32(0), false);
			Slate.ProcessKeyCharEvent(CharEvent);
		}
		AgentOverlay::NotifyText(Text);
		return true;
	}

	bool FocusAt(const FVector2D& Pos, FString& OutError)
	{
		if (!IsEditorAvailable(OutError))
		{
			return false;
		}

		FSlateApplication& Slate = FSlateApplication::Get();
		const TArray<TSharedRef<SWindow>> Windows = Slate.GetInteractiveTopLevelWindows();
		// LocateWidgetInWindow 是 protected；LocateWindowUnderMouse 是公开入口且直接给 FWidgetPath
		const FWidgetPath Path = Slate.LocateWindowUnderMouse(Pos, Windows);
		if (!Path.IsValid())
		{
			OutError = TEXT("该坐标下没有控件");
			return false;
		}
		Slate.SetKeyboardFocus(Path.GetLastWidget(), EFocusCause::SetDirectly);
		return true;
	}

	FVector2D GetSlateCursorPos()
	{
		if (!FSlateApplication::IsInitialized())
		{
			return FVector2D::ZeroVector;
		}
		const UE::Slate::FDeprecateVector2DResult Cursor = FSlateApplication::Get().GetCursorPos();
		return FVector2D(Cursor.X, Cursor.Y);
	}

	bool TakeScreenshot(const FString& FilePath, const FString& TitleContains, const FIntRect& Crop,
	                    FString& OutSavedPath, FIntPoint& OutSize, FString& OutError,
	                    bool bIncludeOverlay)
	{
		if (!IsEditorAvailable(OutError))
		{
			return false;
		}
		if (FilePath.IsEmpty())
		{
			OutError = TEXT("path 为空");
			return false;
		}

		TSharedPtr<SWindow> Target;
		if (!TitleContains.IsEmpty())
		{
			for (const TSharedRef<SWindow>& Window : FSlateApplication::Get().GetTopLevelWindows())
			{
				if (Window->IsVisible() && Window->GetTitle().ToString().Contains(TitleContains))
				{
					Target = Window;
					break;
				}
			}
			if (!Target.IsValid())
			{
				OutError = FString::Printf(TEXT("找不到标题包含[%s]的可见窗口"), *TitleContains);
				return false;
			}
		}
		else
		{
			Target = ActiveNonOverlayWindow();
			if (!Target.IsValid())
			{
				OutError = TEXT("没有激活的顶层窗口（编辑器可能已最小化）");
				return false;
			}
		}

		// **必须把裁剪框夹到窗口内**：D3D11 的 CopySubresourceRegion 会因为
		// "rect 比纹理大" 直接 assert 崩编辑器（pad 给大就会踩到；2026-12-12 崩过一次）。
		const FVector2D WindowSize = Target->GetSizeInScreen();
		const int32 MaxX = FMath::RoundToInt(WindowSize.X);
		const int32 MaxY = FMath::RoundToInt(WindowSize.Y);
		FIntRect EffectiveCrop = Crop;   // 入参是 const 引用，夹取必须落在副本上
		if (!Crop.IsEmpty())
		{
			FIntRect& Clamped = EffectiveCrop;
			Clamped.Min.X = FMath::Clamp(Clamped.Min.X, 0, MaxX);
			Clamped.Min.Y = FMath::Clamp(Clamped.Min.Y, 0, MaxY);
			Clamped.Max.X = FMath::Clamp(Clamped.Max.X, 0, MaxX);
			Clamped.Max.Y = FMath::Clamp(Clamped.Max.Y, 0, MaxY);
			if (Clamped.Width() < 2 || Clamped.Height() < 2)
			{
				OutError = TEXT("裁剪框完全落在窗口外（检查 needle / pad）");
				return false;
			}
		}

		TArray<FColor> Pixels;
		FIntVector Size(0, 0, 0);
		// 关键点：这条路径会让 Slate 把窗口重绘到离屏 RT，读的是 RT 而不是屏幕像素，
		// 所以锁屏 / 屏幕休眠时也能出图（OS 级截图此时只有黑帧）
		if (!FSlateApplication::Get().TakeScreenshot(Target.ToSharedRef(), EffectiveCrop, Pixels, Size))
		{
			OutError = TEXT("Slate 拒绝渲染该窗口（可能被最小化，或窗口尺寸为 0）");
			return false;
		}

		for (FColor& Pixel : Pixels)
		{
			Pixel.A = 255; // 窗口 RT 的 alpha 未必是 1，PNG 里会表现成半透明
		}
		if (bIncludeOverlay)
		{
			const FVector2D TargetWindowPos = Target->GetPositionInScreen();
			const FVector2D TargetWindowSize = Target->GetSizeInScreen();
			const FIntRect Effective = EffectiveCrop.IsEmpty()
				? FIntRect(0, 0, FMath::RoundToInt(TargetWindowSize.X), FMath::RoundToInt(TargetWindowSize.Y))
				: EffectiveCrop;
			const FIntRect ScreenRect(
				FMath::RoundToInt(TargetWindowPos.X) + Effective.Min.X,
				FMath::RoundToInt(TargetWindowPos.Y) + Effective.Min.Y,
				FMath::RoundToInt(TargetWindowPos.X) + Effective.Max.X,
				FMath::RoundToInt(TargetWindowPos.Y) + Effective.Max.Y);
			AgentOverlay::CompositeIntoPixels(Pixels, FIntPoint(Size.X, Size.Y), ScreenRect);
		}

		OutSavedPath = FPaths::IsRelative(FilePath) ? FPaths::Combine(FPaths::ProjectDir(), FilePath) : FilePath;
		OutSavedPath = FPaths::ConvertRelativePathToFull(OutSavedPath);

		TArray64<uint8> Compressed;
		FImageUtils::PNGCompressImageArray(Size.X, Size.Y, Pixels, Compressed);
		if (!FFileHelper::SaveArrayToFile(Compressed, *OutSavedPath))
		{
			OutError = FString::Printf(TEXT("写文件失败: %s"), *OutSavedPath);
			return false;
		}

		OutSize = FIntPoint(Size.X, Size.Y);
		return true;
	}
}
