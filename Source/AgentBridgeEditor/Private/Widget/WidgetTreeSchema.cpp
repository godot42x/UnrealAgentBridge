#include "Widget/WidgetTreeSchema.h"

#include "Components/CanvasPanelSlot.h"
#include "Components/GridSlot.h"
#include "Components/HorizontalBoxSlot.h"
#include "Components/OverlaySlot.h"
#include "Components/PanelSlot.h"
#include "Components/ScrollBoxSlot.h"
#include "Components/SizeBoxSlot.h"
#include "Components/UniformGridSlot.h"
#include "Components/VerticalBoxSlot.h"
#include "Components/Widget.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Engine/Texture.h"
#include "Layout/Margin.h"
#include "Misc/PackageName.h"
#include "Misc/Parse.h"
#include "Styling/SlateBrush.h"
#include "Styling/SlateColor.h"
#include "Types/SlateEnums.h"
#include "UObject/UnrealType.h"
#include "Widgets/Layout/Anchors.h"

namespace AgentWidgetSchema
{
	namespace
	{
		// ── 基础解析 ────────────────────────────────────────────────
		//
		// 这一层的唯一原则：形状不对就报错，不做"尽力而为"的猜测。
		// 布局参数被悄悄改成默认值，比直接失败难查得多。

		bool IsNullValue(const TSharedPtr<FJsonValue>& Value)
		{
			return !Value.IsValid() || Value->IsNull();
		}

		bool ReadNumbers(const TSharedPtr<FJsonValue>& Value, TArray<double>& Out, FString& OutError)
		{
			Out.Reset();
			if (IsNullValue(Value))
			{
				OutError = TEXT("值为 null");
				return false;
			}
			const TArray<TSharedPtr<FJsonValue>>* Array = nullptr;
			if (!Value->TryGetArray(Array) || !Array)
			{
				OutError = TEXT("应为数字数组，如 [0,0,4,4]");
				return false;
			}
			for (const TSharedPtr<FJsonValue>& Item : *Array)
			{
				if (!Item.IsValid() || !Item->TryGetNumber(Out.AddDefaulted_GetRef()))
				{
					Out.Pop();
					OutError = TEXT("数组内含非数字元素");
					return false;
				}
			}
			return true;
		}

		bool ReadObjectNumbers(const TSharedPtr<FJsonObject>& Object, std::initializer_list<const TCHAR*> Keys, TArray<double>& Out)
		{
			Out.Reset();
			for (const TCHAR* Key : Keys)
			{
				double Number = 0.0;
				if (!Object->TryGetNumberField(FString(Key), Number))
				{
					return false;
				}
				Out.Add(Number);
			}
			return true;
		}

		bool ReadFloat(const TSharedPtr<FJsonValue>& Value, float& Out, FString& OutError)
		{
			double Number = 0.0;
			if (IsNullValue(Value) || !Value->TryGetNumber(Number))
			{
				OutError = TEXT("应为数字");
				return false;
			}
			Out = static_cast<float>(Number);
			return true;
		}

		bool ReadInt(const TSharedPtr<FJsonValue>& Value, int32& Out, FString& OutError)
		{
			double Number = 0.0;
			if (IsNullValue(Value) || !Value->TryGetNumber(Number))
			{
				OutError = TEXT("应为整数");
				return false;
			}
			Out = FMath::RoundToInt(Number);
			return true;
		}

		bool ReadBool(const TSharedPtr<FJsonValue>& Value, bool& Out, FString& OutError)
		{
			if (IsNullValue(Value) || !Value->TryGetBool(Out))
			{
				OutError = TEXT("应为 true / false");
				return false;
			}
			return true;
		}

		bool ReadString(const TSharedPtr<FJsonValue>& Value, FString& Out, FString& OutError)
		{
			if (IsNullValue(Value) || !Value->TryGetString(Out))
			{
				OutError = TEXT("应为字符串");
				return false;
			}
			return true;
		}

		/** [x,y] 或 {x:..,y:..} */
		bool ReadVector2D(const TSharedPtr<FJsonValue>& Value, FVector2D& Out, FString& OutError)
		{
			TArray<double> Numbers;
			if (Value.IsValid() && Value->Type == EJson::Object)
			{
				if (ReadObjectNumbers(Value->AsObject(), { TEXT("x"), TEXT("y") }, Numbers))
				{
					Out = FVector2D(Numbers[0], Numbers[1]);
					return true;
				}
			}
			if (!ReadNumbers(Value, Numbers, OutError))
			{
				return false;
			}
			if (Numbers.Num() != 2)
			{
				OutError = TEXT("应为 2 个数字 [x,y]");
				return false;
			}
			Out = FVector2D(Numbers[0], Numbers[1]);
			return true;
		}

		/** [f] / [h,v] / [l,t,r,b] / {left,top,right,bottom} */
		bool ReadMargin(const TSharedPtr<FJsonValue>& Value, FMargin& Out, FString& OutError)
		{
			TArray<double> Numbers;
			if (Value.IsValid() && Value->Type == EJson::Object)
			{
				if (ReadObjectNumbers(Value->AsObject(), { TEXT("left"), TEXT("top"), TEXT("right"), TEXT("bottom") }, Numbers))
				{
					Out = FMargin(Numbers[0], Numbers[1], Numbers[2], Numbers[3]);
					return true;
				}
			}
			if (!ReadNumbers(Value, Numbers, OutError))
			{
				return false;
			}
			switch (Numbers.Num())
			{
			case 1: Out = FMargin(Numbers[0]); return true;
			case 2: Out = FMargin(Numbers[0], Numbers[1]); return true;
			case 4: Out = FMargin(Numbers[0], Numbers[1], Numbers[2], Numbers[3]); return true;
			default:
				OutError = TEXT("应为 1 个、2 个或 4 个数字 [left,top,right,bottom]");
				return false;
			}
		}

		/** [minX,minY,maxX,maxY] 或 {minX,minY,maxX,maxY} */
		bool ReadAnchors(const TSharedPtr<FJsonValue>& Value, FAnchors& Out, FString& OutError)
		{
			TArray<double> Numbers;
			if (Value.IsValid() && Value->Type == EJson::Object)
			{
				if (ReadObjectNumbers(Value->AsObject(), { TEXT("minX"), TEXT("minY"), TEXT("maxX"), TEXT("maxY") }, Numbers))
				{
					Out = FAnchors(Numbers[0], Numbers[1], Numbers[2], Numbers[3]);
					return true;
				}
			}
			if (!ReadNumbers(Value, Numbers, OutError) || Numbers.Num() != 4)
			{
				OutError = TEXT("应为 4 个数字 [minX,minY,maxX,maxY]（全拉伸是 [0,0,1,1]）");
				return false;
			}
			Out = FAnchors(Numbers[0], Numbers[1], Numbers[2], Numbers[3]);
			return true;
		}

		/** "#RRGGBB" / "#RRGGBBAA" / [r,g,b(,a)]（0~1，超过 1.5 视为 0~255） */
		bool ReadColor(const TSharedPtr<FJsonValue>& Value, FLinearColor& Out, FString& OutError)
		{
			FString Text;
			if (Value.IsValid() && Value->TryGetString(Text))
			{
				if (!Text.StartsWith(TEXT("#")))
				{
					OutError = TEXT("颜色字符串需以 # 开头，如 \"#FFFFFF\" 或 \"#FFFFFF80\"");
					return false;
				}
				FString Hex = Text.RightChop(1);
				if (Hex.Len() == 6)
				{
					Hex += TEXT("FF");
				}
				if (Hex.Len() != 8)
				{
					OutError = TEXT("颜色需为 #RRGGBB 或 #RRGGBBAA");
					return false;
				}
				const uint32 Packed = static_cast<uint32>(FParse::HexNumber(*Hex));
				const FColor Srgb(
					static_cast<uint8>((Packed >> 24) & 0xFF),
					static_cast<uint8>((Packed >> 16) & 0xFF),
					static_cast<uint8>((Packed >> 8) & 0xFF),
					static_cast<uint8>(Packed & 0xFF));
				Out = FLinearColor::FromSRGBColor(Srgb);
				return true;
			}

			TArray<double> Numbers;
			if (!ReadNumbers(Value, Numbers, OutError))
			{
				return false;
			}
			if (Numbers.Num() != 3 && Numbers.Num() != 4)
			{
				OutError = TEXT("颜色数组需为 [r,g,b] 或 [r,g,b,a]");
				return false;
			}
			// 0~255 的写法很容易被误用（编辑器 UI 里显示的是 0~255），
			// 用"任一通道大于 1.5"判断而不要求显式声明，避免 128,128,128 变成纯白。
			bool bByteRange = false;
			for (double Number : Numbers)
			{
				if (Number > 1.5)
				{
					bByteRange = true;
					break;
				}
			}
			const float Scale = bByteRange ? (1.0f / 255.0f) : 1.0f;
			Out = FLinearColor(
				static_cast<float>(Numbers[0]) * Scale,
				static_cast<float>(Numbers[1]) * Scale,
				static_cast<float>(Numbers[2]) * Scale,
				Numbers.Num() == 4 ? static_cast<float>(Numbers[3]) * Scale : 1.0f);
			return true;
		}

		bool ReadAlignHorizontal(const FString& Text, EHorizontalAlignment& Out, FString& OutError)
		{
			const FString Normalized = Text.Replace(TEXT("HAlign_"), TEXT(""), ESearchCase::IgnoreCase);
			if (Normalized.Equals(TEXT("Fill"), ESearchCase::IgnoreCase)) { Out = HAlign_Fill; return true; }
			if (Normalized.Equals(TEXT("Left"), ESearchCase::IgnoreCase)) { Out = HAlign_Left; return true; }
			if (Normalized.Equals(TEXT("Center"), ESearchCase::IgnoreCase)) { Out = HAlign_Center; return true; }
			if (Normalized.Equals(TEXT("Right"), ESearchCase::IgnoreCase)) { Out = HAlign_Right; return true; }
			OutError = TEXT("水平对齐只能是 Fill / Left / Center / Right");
			return false;
		}

		bool ReadAlignVertical(const FString& Text, EVerticalAlignment& Out, FString& OutError)
		{
			const FString Normalized = Text.Replace(TEXT("VAlign_"), TEXT(""), ESearchCase::IgnoreCase);
			if (Normalized.Equals(TEXT("Fill"), ESearchCase::IgnoreCase)) { Out = VAlign_Fill; return true; }
			if (Normalized.Equals(TEXT("Top"), ESearchCase::IgnoreCase)) { Out = VAlign_Top; return true; }
			if (Normalized.Equals(TEXT("Center"), ESearchCase::IgnoreCase)) { Out = VAlign_Center; return true; }
			if (Normalized.Equals(TEXT("Bottom"), ESearchCase::IgnoreCase)) { Out = VAlign_Bottom; return true; }
			OutError = TEXT("垂直对齐只能是 Fill / Top / Center / Bottom");
			return false;
		}

		/** "Fill" / "Auto" / {rule:"Fill",value:1.0} */
		bool ReadChildSize(const TSharedPtr<FJsonValue>& Value, FSlateChildSize& Out, FString& OutError)
		{
			FString Rule;
			float SizeValue = 1.0f;

			if (Value.IsValid() && Value->Type == EJson::Object)
			{
				const TSharedPtr<FJsonObject> Object = Value->AsObject();
				if (!Object.IsValid() || !Object->TryGetStringField(TEXT("rule"), Rule))
				{
					OutError = TEXT("size 对象需含 rule（Fill / Auto）");
					return false;
				}
				double Number = 0.0;
				if (Object->TryGetNumberField(TEXT("value"), Number))
				{
					SizeValue = static_cast<float>(Number);
				}
			}
			else if (!ReadString(Value, Rule, OutError))
			{
				return false;
			}

			Out.Value = SizeValue;
			if (Rule.Equals(TEXT("Fill"), ESearchCase::IgnoreCase))
			{
				Out.SizeRule = ESlateSizeRule::Fill;
				return true;
			}
			if (Rule.Equals(TEXT("Auto"), ESearchCase::IgnoreCase) || Rule.Equals(TEXT("Automatic"), ESearchCase::IgnoreCase))
			{
				Out.SizeRule = ESlateSizeRule::Automatic;
				return true;
			}
			OutError = TEXT("size 只能是 Fill / Auto");
			return false;
		}

		FString AlignToString(EHorizontalAlignment Value)
		{
			switch (Value)
			{
			case HAlign_Left: return TEXT("Left");
			case HAlign_Center: return TEXT("Center");
			case HAlign_Right: return TEXT("Right");
			default: return TEXT("Fill");
			}
		}

		FString AlignToString(EVerticalAlignment Value)
		{
			switch (Value)
			{
			case VAlign_Top: return TEXT("Top");
			case VAlign_Center: return TEXT("Center");
			case VAlign_Bottom: return TEXT("Bottom");
			default: return TEXT("Fill");
			}
		}

		// 参数取 double：FVector2D 的分量在 UE5 是 double，float 形参会触发窄化编译错误。
		// 传 float 的地方会隐式加宽，不需要逐处 cast。
		TArray<TSharedPtr<FJsonValue>> FloatsToJson(std::initializer_list<double> Values)
		{
			TArray<TSharedPtr<FJsonValue>> Array;
			Array.Reserve(static_cast<int32>(Values.size()));
			for (double Value : Values)
			{
				Array.Add(MakeShared<FJsonValueNumber>(Value));
			}
			return Array;
		}

		/** 未知字段统一报错，并附上该槽位类型支持的字段 */
		bool RejectUnknownField(const TCHAR* Field, const UPanelSlot* Slot, FString& OutError)
		{
			OutError = FString::Printf(TEXT("槽位 %s 不支持字段「%s」。该槽位可写：%s"),
				Slot ? *Slot->GetClass()->GetName() : TEXT("(null)"), Field, *DescribeSlotFields(Slot));
			return false;
		}

		bool ApplyPadding(UPanelSlot* Slot, const TSharedPtr<FJsonValue>& Value, FString& OutError)
		{
			FMargin Margin;
			if (!ReadMargin(Value, Margin, OutError))
			{
				return false;
			}
			if (UOverlaySlot* Overlay = Cast<UOverlaySlot>(Slot)) { Overlay->SetPadding(Margin); return true; }
			if (UVerticalBoxSlot* VBox = Cast<UVerticalBoxSlot>(Slot)) { VBox->SetPadding(Margin); return true; }
			if (UHorizontalBoxSlot* HBox = Cast<UHorizontalBoxSlot>(Slot)) { HBox->SetPadding(Margin); return true; }
			if (UScrollBoxSlot* Scroll = Cast<UScrollBoxSlot>(Slot)) { Scroll->SetPadding(Margin); return true; }
			if (UGridSlot* Grid = Cast<UGridSlot>(Slot)) { Grid->SetPadding(Margin); return true; }
			if (USizeBoxSlot* SizeBox = Cast<USizeBoxSlot>(Slot)) { SizeBox->SetPadding(Margin); return true; }
			return RejectUnknownField(TEXT("padding"), Slot, OutError);
		}
	}

	FString DescribeSlotFields(const UPanelSlot* Slot)
	{
		if (!Slot)
		{
			return TEXT("(无槽位)");
		}
		if (Slot->IsA<UCanvasPanelSlot>())
		{
			return TEXT("anchors / offsets / alignment / autoSize / zOrder / position / size");
		}
		if (Slot->IsA<UVerticalBoxSlot>() || Slot->IsA<UHorizontalBoxSlot>() || Slot->IsA<UScrollBoxSlot>())
		{
			return TEXT("padding / hAlign / vAlign / size");
		}
		if (Slot->IsA<UGridSlot>())
		{
			return TEXT("row / column / rowSpan / columnSpan / layer / nudge / padding / hAlign / vAlign");
		}
		if (Slot->IsA<UUniformGridSlot>())
		{
			return TEXT("row / column / hAlign / vAlign");
		}
		if (Slot->IsA<UOverlaySlot>() || Slot->IsA<USizeBoxSlot>())
		{
			return TEXT("padding / hAlign / vAlign");
		}
		return FString::Printf(TEXT("(暂未支持 %s，可在 WidgetTreeSchema.cpp 里补映射)"), *Slot->GetClass()->GetName());
	}

	bool ApplySlotJson(UPanelSlot* Slot, const TSharedPtr<FJsonObject>& Spec, FString& OutError)
	{
		if (!Slot)
		{
			OutError = TEXT("槽位为空（控件尚未挂到父容器上）");
			return false;
		}
		if (!Spec.IsValid())
		{
			return true;
		}

		Slot->Modify();

		bool bHasOffsets = false;
		bool bHasPositionOrSize = false;
		for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : Spec->Values)
		{
			if (IsNullValue(Pair.Value))
			{
				continue;
			}
			const FString& Field = Pair.Key;
			const TSharedPtr<FJsonValue>& Value = Pair.Value;
			FString FieldError;

			if (UCanvasPanelSlot* Canvas = Cast<UCanvasPanelSlot>(Slot))
			{
				if (Field == TEXT("anchors"))
				{
					FAnchors Anchors;
					if (!ReadAnchors(Value, Anchors, FieldError)) { OutError = FString::Printf(TEXT("anchors: %s"), *FieldError); return false; }
					Canvas->SetAnchors(Anchors);
					continue;
				}
				if (Field == TEXT("offsets"))
				{
					FMargin Offsets;
					if (!ReadMargin(Value, Offsets, FieldError)) { OutError = FString::Printf(TEXT("offsets: %s"), *FieldError); return false; }
					Canvas->SetOffsets(Offsets);
					bHasOffsets = true;
					continue;
				}
				if (Field == TEXT("alignment"))
				{
					FVector2D Alignment;
					if (!ReadVector2D(Value, Alignment, FieldError)) { OutError = FString::Printf(TEXT("alignment: %s"), *FieldError); return false; }
					Canvas->SetAlignment(Alignment);
					continue;
				}
				if (Field == TEXT("autoSize") || Field == TEXT("auto_size"))
				{
					bool bAutoSize = false;
					if (!ReadBool(Value, bAutoSize, FieldError)) { OutError = FString::Printf(TEXT("autoSize: %s"), *FieldError); return false; }
					Canvas->SetAutoSize(bAutoSize);
					continue;
				}
				if (Field == TEXT("zOrder") || Field == TEXT("z_order"))
				{
					int32 ZOrder = 0;
					if (!ReadInt(Value, ZOrder, FieldError)) { OutError = FString::Printf(TEXT("zOrder: %s"), *FieldError); return false; }
					Canvas->SetZOrder(ZOrder);
					continue;
				}
				if (Field == TEXT("position"))
				{
					FVector2D Position;
					if (!ReadVector2D(Value, Position, FieldError)) { OutError = FString::Printf(TEXT("position: %s"), *FieldError); return false; }
					Canvas->SetPosition(Position);
					bHasPositionOrSize = true;
					continue;
				}
				if (Field == TEXT("size"))
				{
					FVector2D Size;
					if (!ReadVector2D(Value, Size, FieldError)) { OutError = FString::Printf(TEXT("size: %s"), *FieldError); return false; }
					Canvas->SetSize(Size);
					bHasPositionOrSize = true;
					continue;
				}
				return RejectUnknownField(*Field, Slot, OutError);
			}

			if (Field == TEXT("padding"))
			{
				if (!ApplyPadding(Slot, Value, OutError)) { return false; }
				continue;
			}

			if (Field == TEXT("hAlign") || Field == TEXT("horizontalAlignment") || Field == TEXT("horizontal_alignment"))
			{
				FString Text;
				EHorizontalAlignment Alignment = HAlign_Fill;
				if (!ReadString(Value, Text, FieldError) || !ReadAlignHorizontal(Text, Alignment, FieldError))
				{
					OutError = FString::Printf(TEXT("hAlign: %s"), *FieldError);
					return false;
				}
				if (UOverlaySlot* Overlay = Cast<UOverlaySlot>(Slot)) { Overlay->SetHorizontalAlignment(Alignment); }
				else if (UVerticalBoxSlot* VBox = Cast<UVerticalBoxSlot>(Slot)) { VBox->SetHorizontalAlignment(Alignment); }
				else if (UHorizontalBoxSlot* HBox = Cast<UHorizontalBoxSlot>(Slot)) { HBox->SetHorizontalAlignment(Alignment); }
				else if (UScrollBoxSlot* Scroll = Cast<UScrollBoxSlot>(Slot)) { Scroll->SetHorizontalAlignment(Alignment); }
				else if (UGridSlot* Grid = Cast<UGridSlot>(Slot)) { Grid->SetHorizontalAlignment(Alignment); }
				else if (UUniformGridSlot* Uniform = Cast<UUniformGridSlot>(Slot)) { Uniform->SetHorizontalAlignment(Alignment); }
				else if (USizeBoxSlot* SizeBox = Cast<USizeBoxSlot>(Slot)) { SizeBox->SetHorizontalAlignment(Alignment); }
				else { return RejectUnknownField(*Field, Slot, OutError); }
				continue;
			}

			if (Field == TEXT("vAlign") || Field == TEXT("verticalAlignment") || Field == TEXT("vertical_alignment"))
			{
				FString Text;
				EVerticalAlignment Alignment = VAlign_Fill;
				if (!ReadString(Value, Text, FieldError) || !ReadAlignVertical(Text, Alignment, FieldError))
				{
					OutError = FString::Printf(TEXT("vAlign: %s"), *FieldError);
					return false;
				}
				if (UOverlaySlot* Overlay = Cast<UOverlaySlot>(Slot)) { Overlay->SetVerticalAlignment(Alignment); }
				else if (UVerticalBoxSlot* VBox = Cast<UVerticalBoxSlot>(Slot)) { VBox->SetVerticalAlignment(Alignment); }
				else if (UHorizontalBoxSlot* HBox = Cast<UHorizontalBoxSlot>(Slot)) { HBox->SetVerticalAlignment(Alignment); }
				else if (UScrollBoxSlot* Scroll = Cast<UScrollBoxSlot>(Slot)) { Scroll->SetVerticalAlignment(Alignment); }
				else if (UGridSlot* Grid = Cast<UGridSlot>(Slot)) { Grid->SetVerticalAlignment(Alignment); }
				else if (UUniformGridSlot* Uniform = Cast<UUniformGridSlot>(Slot)) { Uniform->SetVerticalAlignment(Alignment); }
				else if (USizeBoxSlot* SizeBox = Cast<USizeBoxSlot>(Slot)) { SizeBox->SetVerticalAlignment(Alignment); }
				else { return RejectUnknownField(*Field, Slot, OutError); }
				continue;
			}

			if (Field == TEXT("size") && (Slot->IsA<UVerticalBoxSlot>() || Slot->IsA<UHorizontalBoxSlot>() || Slot->IsA<UScrollBoxSlot>()))
			{
				FSlateChildSize ChildSize;
				if (!ReadChildSize(Value, ChildSize, FieldError)) { OutError = FString::Printf(TEXT("size: %s"), *FieldError); return false; }
				if (UVerticalBoxSlot* VBox = Cast<UVerticalBoxSlot>(Slot)) { VBox->SetSize(ChildSize); }
				else if (UHorizontalBoxSlot* HBox = Cast<UHorizontalBoxSlot>(Slot)) { HBox->SetSize(ChildSize); }
				else if (UScrollBoxSlot* Scroll = Cast<UScrollBoxSlot>(Slot)) { Scroll->SetSize(ChildSize); }
				continue;
			}

			if (Field == TEXT("row") || Field == TEXT("column") || Field == TEXT("rowSpan") || Field == TEXT("columnSpan") || Field == TEXT("layer"))
			{
				int32 Number = 0;
				if (!ReadInt(Value, Number, FieldError)) { OutError = FString::Printf(TEXT("%s: %s"), *Field, *FieldError); return false; }
				if (UGridSlot* Grid = Cast<UGridSlot>(Slot))
				{
					if (Field == TEXT("row")) { Grid->SetRow(Number); }
					else if (Field == TEXT("column")) { Grid->SetColumn(Number); }
					else if (Field == TEXT("rowSpan")) { Grid->SetRowSpan(Number); }
					else if (Field == TEXT("columnSpan")) { Grid->SetColumnSpan(Number); }
					else { Grid->SetLayer(Number); }
					continue;
				}
				if (UUniformGridSlot* Uniform = Cast<UUniformGridSlot>(Slot))
				{
					if (Field == TEXT("row")) { Uniform->SetRow(Number); continue; }
					if (Field == TEXT("column")) { Uniform->SetColumn(Number); continue; }
				}
				return RejectUnknownField(*Field, Slot, OutError);
			}

			if (Field == TEXT("nudge") && Slot->IsA<UGridSlot>())
			{
				FVector2D Nudge;
				if (!ReadVector2D(Value, Nudge, FieldError)) { OutError = FString::Printf(TEXT("nudge: %s"), *FieldError); return false; }
				Cast<UGridSlot>(Slot)->SetNudge(Nudge);
				continue;
			}

			return RejectUnknownField(*Field, Slot, OutError);
		}

		// offsets 与 position/size 都是"写同一份 LayoutData"的不同表达，同时出现时后者覆盖前者，
		// 结果取决于 JSON 键序 —— 这种不确定性必须在写入前拒掉。
		if (bHasOffsets && bHasPositionOrSize)
		{
			OutError = TEXT("offsets 与 position/size 互斥：offsets 直接写四边偏移，position/size 由锚点换算，二者同时给结果不确定");
			return false;
		}
		return true;
	}

	TSharedPtr<FJsonObject> ExportSlotJson(const UPanelSlot* Slot)
	{
		TSharedPtr<FJsonObject> Result = MakeShared<FJsonObject>();
		if (!Slot)
		{
			return Result;
		}

		if (const UCanvasPanelSlot* Canvas = Cast<UCanvasPanelSlot>(Slot))
		{
			const FAnchorData& Layout = Canvas->GetLayout();
			Result->SetArrayField(TEXT("anchors"), FloatsToJson({
				Layout.Anchors.Minimum.X, Layout.Anchors.Minimum.Y,
				Layout.Anchors.Maximum.X, Layout.Anchors.Maximum.Y }));
			Result->SetArrayField(TEXT("offsets"), FloatsToJson({
				Layout.Offsets.Left, Layout.Offsets.Top, Layout.Offsets.Right, Layout.Offsets.Bottom }));
			Result->SetArrayField(TEXT("alignment"), FloatsToJson({
				Layout.Alignment.X, Layout.Alignment.Y }));
			Result->SetBoolField(TEXT("autoSize"), Canvas->GetAutoSize());
			Result->SetNumberField(TEXT("zOrder"), Canvas->GetZOrder());
			return Result;
		}

		if (const UGridSlot* Grid = Cast<UGridSlot>(Slot))
		{
			Result->SetNumberField(TEXT("row"), Grid->GetRow());
			Result->SetNumberField(TEXT("column"), Grid->GetColumn());
			Result->SetNumberField(TEXT("rowSpan"), Grid->GetRowSpan());
			Result->SetNumberField(TEXT("columnSpan"), Grid->GetColumnSpan());
			Result->SetNumberField(TEXT("layer"), Grid->GetLayer());
			Result->SetArrayField(TEXT("nudge"), FloatsToJson({ static_cast<float>(Grid->GetNudge().X), static_cast<float>(Grid->GetNudge().Y) }));
			const FMargin& Padding = Grid->GetPadding();
			Result->SetArrayField(TEXT("padding"), FloatsToJson({ Padding.Left, Padding.Top, Padding.Right, Padding.Bottom }));
			Result->SetStringField(TEXT("hAlign"), AlignToString(Grid->GetHorizontalAlignment()));
			Result->SetStringField(TEXT("vAlign"), AlignToString(Grid->GetVerticalAlignment()));
			return Result;
		}

		if (const UUniformGridSlot* Uniform = Cast<UUniformGridSlot>(Slot))
		{
			Result->SetNumberField(TEXT("row"), Uniform->GetRow());
			Result->SetNumberField(TEXT("column"), Uniform->GetColumn());
			Result->SetStringField(TEXT("hAlign"), AlignToString(Uniform->GetHorizontalAlignment()));
			Result->SetStringField(TEXT("vAlign"), AlignToString(Uniform->GetVerticalAlignment()));
			return Result;
		}

		if (const UVerticalBoxSlot* VBox = Cast<UVerticalBoxSlot>(Slot))
		{
			const FMargin& Padding = VBox->GetPadding();
			Result->SetArrayField(TEXT("padding"), FloatsToJson({ Padding.Left, Padding.Top, Padding.Right, Padding.Bottom }));
			Result->SetStringField(TEXT("hAlign"), AlignToString(VBox->GetHorizontalAlignment()));
			Result->SetStringField(TEXT("vAlign"), AlignToString(VBox->GetVerticalAlignment()));
			const FSlateChildSize& ChildSize = VBox->GetSize();
			Result->SetStringField(TEXT("size"), ChildSize.SizeRule == ESlateSizeRule::Fill ? TEXT("Fill") : TEXT("Auto"));
			Result->SetNumberField(TEXT("sizeValue"), ChildSize.Value);
			return Result;
		}

		if (const UHorizontalBoxSlot* HBox = Cast<UHorizontalBoxSlot>(Slot))
		{
			const FMargin& Padding = HBox->GetPadding();
			Result->SetArrayField(TEXT("padding"), FloatsToJson({ Padding.Left, Padding.Top, Padding.Right, Padding.Bottom }));
			Result->SetStringField(TEXT("hAlign"), AlignToString(HBox->GetHorizontalAlignment()));
			Result->SetStringField(TEXT("vAlign"), AlignToString(HBox->GetVerticalAlignment()));
			const FSlateChildSize& ChildSize = HBox->GetSize();
			Result->SetStringField(TEXT("size"), ChildSize.SizeRule == ESlateSizeRule::Fill ? TEXT("Fill") : TEXT("Auto"));
			Result->SetNumberField(TEXT("sizeValue"), ChildSize.Value);
			return Result;
		}

		if (const UScrollBoxSlot* Scroll = Cast<UScrollBoxSlot>(Slot))
		{
			const FMargin& Padding = Scroll->GetPadding();
			Result->SetArrayField(TEXT("padding"), FloatsToJson({ Padding.Left, Padding.Top, Padding.Right, Padding.Bottom }));
			Result->SetStringField(TEXT("hAlign"), AlignToString(Scroll->GetHorizontalAlignment()));
			Result->SetStringField(TEXT("vAlign"), AlignToString(Scroll->GetVerticalAlignment()));
			return Result;
		}

		if (const UOverlaySlot* Overlay = Cast<UOverlaySlot>(Slot))
		{
			const FMargin& Padding = Overlay->GetPadding();
			Result->SetArrayField(TEXT("padding"), FloatsToJson({ Padding.Left, Padding.Top, Padding.Right, Padding.Bottom }));
			Result->SetStringField(TEXT("hAlign"), AlignToString(Overlay->GetHorizontalAlignment()));
			Result->SetStringField(TEXT("vAlign"), AlignToString(Overlay->GetVerticalAlignment()));
			return Result;
		}

		if (const USizeBoxSlot* SizeBox = Cast<USizeBoxSlot>(Slot))
		{
			const FMargin& Padding = SizeBox->GetPadding();
			Result->SetArrayField(TEXT("padding"), FloatsToJson({ Padding.Left, Padding.Top, Padding.Right, Padding.Bottom }));
			Result->SetStringField(TEXT("hAlign"), AlignToString(SizeBox->GetHorizontalAlignment()));
			Result->SetStringField(TEXT("vAlign"), AlignToString(SizeBox->GetVerticalAlignment()));
			return Result;
		}

		return Result;
	}

	// ── 属性写入 ────────────────────────────────────────────────────

	namespace
	{
		/** 这些属性是树的连接关系，写它会破坏控件树结构（与导出侧 ShouldSkipSlotProperty 同源）。 */
		bool IsStructuralProperty(const FString& Name)
		{
			static const TSet<FString> Skip = { TEXT("Parent"), TEXT("Slot"), TEXT("Widget"), TEXT("Content") };
			return Skip.Contains(Name);
		}

		bool SetEnumValue(UEnum* Enum, int64 Value, FProperty* Prop, void* ValuePtr, FString& OutError)
		{
			if (!Enum)
			{
				OutError = TEXT("枚举信息缺失");
				return false;
			}
			const bool bValid = Enum->IsValidEnumValue(Value);
			if (!bValid)
			{
				OutError = FString::Printf(TEXT("%lld 不是 %s 的合法值"), Value, *Enum->GetName());
				return false;
			}
			if (FByteProperty* ByteProp = CastField<FByteProperty>(Prop))
			{
				ByteProp->SetPropertyValue(ValuePtr, static_cast<uint8>(Value));
				return true;
			}
			if (FEnumProperty* EnumProp = CastField<FEnumProperty>(Prop))
			{
				EnumProp->GetUnderlyingProperty()->SetIntPropertyValue(ValuePtr, Value);
				return true;
			}
			OutError = TEXT("枚举属性类型无法识别");
			return false;
		}

		bool SetStructValue(FStructProperty* StructProp, void* ValuePtr, const TSharedPtr<FJsonValue>& Value, FString& OutError)
		{
			const FString StructName = StructProp->Struct ? StructProp->Struct->GetName() : FString();

			if (StructName == TEXT("Vector2D"))
			{
				FVector2D Vector;
				if (!ReadVector2D(Value, Vector, OutError)) { return false; }
				*static_cast<FVector2D*>(ValuePtr) = Vector;
				return true;
			}
			if (StructName == TEXT("Margin"))
			{
				FMargin Margin;
				if (!ReadMargin(Value, Margin, OutError)) { return false; }
				*static_cast<FMargin*>(ValuePtr) = Margin;
				return true;
			}
			if (StructName == TEXT("LinearColor"))
			{
				FLinearColor Color;
				if (!ReadColor(Value, Color, OutError)) { return false; }
				*static_cast<FLinearColor*>(ValuePtr) = Color;
				return true;
			}
			if (StructName == TEXT("SlateColor"))
			{
				FLinearColor Color;
				if (!ReadColor(Value, Color, OutError)) { return false; }
				*static_cast<FSlateColor*>(ValuePtr) = FSlateColor(Color);
				return true;
			}
			if (StructName == TEXT("SlateBrush"))
			{
				FSlateBrush& Brush = *static_cast<FSlateBrush*>(ValuePtr);
				const TSharedPtr<FJsonObject> Object = Value.IsValid() ? Value->AsObject() : nullptr;
				if (!Object.IsValid())
				{
					OutError = TEXT("Brush 需要对象：{\"texture\":\"/Game/..\", \"tint\":\"#FFFFFF\"}");
					return false;
				}
				FString TexturePath;
				if (Object->TryGetStringField(TEXT("texture"), TexturePath) && !TexturePath.IsEmpty())
				{
					UTexture* Texture = LoadObject<UTexture>(nullptr, *TexturePath);
					if (!Texture)
					{
						OutError = FString::Printf(TEXT("找不到贴图 %s"), *TexturePath);
						return false;
					}
					Brush.SetResourceObject(Texture);
					Brush.DrawAs = ESlateBrushDrawType::Image;
					Brush.SetImageSize(FVector2D(Texture->GetSurfaceWidth(), Texture->GetSurfaceHeight()));
				}
				const TSharedPtr<FJsonValue> TintValue = Object->Values.Contains(TEXT("tint")) ? Object->Values[TEXT("tint")] : nullptr;
				if (!IsNullValue(TintValue))
				{
					FLinearColor Tint;
					if (!ReadColor(TintValue, Tint, OutError)) { return false; }
					Brush.TintColor = FSlateColor(Tint);
				}
				return true;
			}

			OutError = FString::Printf(
				TEXT("结构体 %s 暂不支持写入（已支持 Vector2D / Margin / LinearColor / SlateColor / SlateBrush）。")
				TEXT("字体、九宫格边距这类复合结构需要显式子键，暂未开放"), *StructName);
			return false;
		}
	}

	bool SetPropertyFromJson(UObject* Owner, FProperty* Prop, const TSharedPtr<FJsonValue>& Value, FString& OutError)
	{
		if (!Owner || !Prop)
		{
			OutError = TEXT("属性或对象为空");
			return false;
		}
		if (IsNullValue(Value))
		{
			return true; // null 表示"不改"，便于同一份模板复用
		}

		void* ValuePtr = Prop->ContainerPtrToValuePtr<void>(Owner);

		if (FBoolProperty* BoolProp = CastField<FBoolProperty>(Prop))
		{
			bool bValue = false;
			if (!ReadBool(Value, bValue, OutError)) { return false; }
			BoolProp->SetPropertyValue(ValuePtr, bValue);
			return true;
		}
		if (FTextProperty* TextProp = CastField<FTextProperty>(Prop))
		{
			FString Text;
			if (!ReadString(Value, Text, OutError)) { return false; }
			TextProp->SetPropertyValue(ValuePtr, FText::FromString(Text));
			return true;
		}
		if (FStrProperty* StrProp = CastField<FStrProperty>(Prop))
		{
			FString Text;
			if (!ReadString(Value, Text, OutError)) { return false; }
			StrProp->SetPropertyValue(ValuePtr, Text);
			return true;
		}
		if (FNameProperty* NameProp = CastField<FNameProperty>(Prop))
		{
			FString Text;
			if (!ReadString(Value, Text, OutError)) { return false; }
			NameProp->SetPropertyValue(ValuePtr, FName(*Text));
			return true;
		}
		if (FByteProperty* ByteProp = CastField<FByteProperty>(Prop))
		{
			if (ByteProp->Enum)
			{
				FString Text;
				if (Value->TryGetString(Text))
				{
					const int64 EnumValue = ByteProp->Enum->GetValueByNameString(Text);
					if (EnumValue == INDEX_NONE)
					{
						OutError = FString::Printf(TEXT("「%s」不是 %s 的合法枚举名"), *Text, *ByteProp->Enum->GetName());
						return false;
					}
					ByteProp->SetPropertyValue(ValuePtr, static_cast<uint8>(EnumValue));
					return true;
				}
			}
			int32 Number = 0;
			if (!ReadInt(Value, Number, OutError)) { return false; }
			ByteProp->SetPropertyValue(ValuePtr, static_cast<uint8>(Number));
			return true;
		}
		if (FEnumProperty* EnumProp = CastField<FEnumProperty>(Prop))
		{
			FString Text;
			if (Value->TryGetString(Text))
			{
				const int64 EnumValue = EnumProp->GetEnum()->GetValueByNameString(Text);
				if (EnumValue == INDEX_NONE)
				{
					OutError = FString::Printf(TEXT("「%s」不是 %s 的合法枚举名"), *Text, *EnumProp->GetEnum()->GetName());
					return false;
				}
				return SetEnumValue(EnumProp->GetEnum(), EnumValue, Prop, ValuePtr, OutError);
			}
			double Number = 0.0;
			if (Value->TryGetNumber(Number))
			{
				return SetEnumValue(EnumProp->GetEnum(), static_cast<int64>(Number), Prop, ValuePtr, OutError);
			}
			OutError = TEXT("枚举属性需要枚举名（字符串）或整数值");
			return false;
		}
		if (FNumericProperty* NumericProp = CastField<FNumericProperty>(Prop))
		{
			double Number = 0.0;
			if (IsNullValue(Value) || !Value->TryGetNumber(Number))
			{
				OutError = TEXT("应为数字");
				return false;
			}
			if (NumericProp->IsInteger())
			{
				NumericProp->SetIntPropertyValue(ValuePtr, static_cast<int64>(FMath::RoundToDouble(Number)));
			}
			else
			{
				NumericProp->SetFloatingPointPropertyValue(ValuePtr, Number);
			}
			return true;
		}
		if (FStructProperty* StructProp = CastField<FStructProperty>(Prop))
		{
			return SetStructValue(StructProp, ValuePtr, Value, OutError);
		}
		if (FObjectPropertyBase* ObjectProp = CastField<FObjectPropertyBase>(Prop))
		{
			FString Path;
			if (Value->Type == EJson::Null || (Value->TryGetString(Path) && Path.IsEmpty()))
			{
				ObjectProp->SetObjectPropertyValue(ValuePtr, nullptr);
				return true;
			}
			if (!ReadString(Value, Path, OutError)) { return false; }
			UObject* Loaded = LoadObject<UObject>(nullptr, *Path);
			if (!Loaded)
			{
				OutError = FString::Printf(TEXT("找不到对象 %s（需要可被 LoadObject 解析的完整路径）"), *Path);
				return false;
			}
			if (ObjectProp->PropertyClass && !Loaded->IsA(ObjectProp->PropertyClass))
			{
				OutError = FString::Printf(TEXT("%s 不是 %s 的实例"), *Path, *ObjectProp->PropertyClass->GetName());
				return false;
			}
			ObjectProp->SetObjectPropertyValue(ValuePtr, Loaded);
			return true;
		}
		if (FArrayProperty* ArrayProp = CastField<FArrayProperty>(Prop))
		{
			OutError = FString::Printf(TEXT("数组属性 %s 暂不支持写入"), *Prop->GetName());
			return false;
		}

		OutError = FString::Printf(TEXT("属性 %s 的类型 %s 暂不支持写入"), *Prop->GetName(), *Prop->GetCPPType());
		return false;
	}

	bool ApplyPropsJson(UWidget* Widget, const TSharedPtr<FJsonObject>& Spec, FString& OutError, TArray<FString>* OutWarnings)
	{
		if (!Widget)
		{
			OutError = TEXT("控件为空");
			return false;
		}
		if (!Spec.IsValid())
		{
			return true;
		}

		Widget->Modify();

		for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : Spec->Values)
		{
			const FString& Name = Pair.Key;
			if (IsNullValue(Pair.Value) || IsStructuralProperty(Name))
			{
				continue;
			}

			FProperty* Prop = FindFProperty<FProperty>(Widget->GetClass(), FName(*Name));
			if (!Prop)
			{
				OutError = FString::Printf(
					TEXT("控件「%s」(%s) 上没有属性「%s」。先用 export_widget_tree 看它有哪些 props"),
					*Widget->GetName(), *Widget->GetClass()->GetName(), *Name);
				return false;
			}

			FString FieldError;
			if (!SetPropertyFromJson(Widget, Prop, Pair.Value, FieldError))
			{
				OutError = FString::Printf(TEXT("%s.%s: %s"), *Widget->GetName(), *Name, *FieldError);
				return false;
			}
		}
		return true;
	}
}
