#include "Bridge/AgentWidgetTreeExport.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "Blueprint/WidgetTree.h"
#include "Components/PanelSlot.h"
#include "Components/PanelWidget.h"
#include "Components/Widget.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Fonts/SlateFontInfo.h"
#include "Layout/Margin.h"
#include "Modules/ModuleManager.h"
#include "Styling/SlateBrush.h"
#include "Styling/SlateColor.h"
#include "UObject/UnrealType.h"
#include "WidgetBlueprint.h"
#include "Widgets/Layout/Anchors.h"

DEFINE_LOG_CATEGORY_STATIC(LogAgentWidgetTree, Log, All);

namespace AgentWidgetTree
{
	namespace
	{
		// ── 基础格式化 ────────────────────────────────────────────────

		FString ColorToHex(const FLinearColor& Color)
		{
			const FColor Srgb = Color.ToFColor(/*bSRGB=*/true);
			return FString::Printf(TEXT("#%02X%02X%02X%02X"), Srgb.R, Srgb.G, Srgb.B, Srgb.A);
		}

		FString FormatVector2D(const FVector2D& Value)
		{
			return FString::Printf(TEXT("%s,%s"), *FString::SanitizeFloat(Value.X), *FString::SanitizeFloat(Value.Y));
		}

		FString FormatMargin(const FMargin& Margin)
		{
			return FString::Printf(TEXT("%s,%s,%s,%s"),
			                       *FString::SanitizeFloat(Margin.Left), *FString::SanitizeFloat(Margin.Top),
			                       *FString::SanitizeFloat(Margin.Right), *FString::SanitizeFloat(Margin.Bottom));
		}

		FString FormatAnchors(const FAnchors& Anchors)
		{
			return FString::Printf(TEXT("(%s)-(%s)"), *FormatVector2D(Anchors.Minimum), *FormatVector2D(Anchors.Maximum));
		}

		FString FormatFont(const FSlateFontInfo& Font)
		{
			// 只报"能对应回配置"的三件事：字号、字面(字重)、字体资产。字体资产为空表示走默认字体。
			// FSlateFontInfo::Size 在 5.7 是 float，用 %d 会被 Printf 的编译期格式检查拒绝
			FString Out = FString::Printf(TEXT("%.0f"), Font.Size);
			if (!Font.TypefaceFontName.IsNone())
			{
				Out += FString::Printf(TEXT("/%s"), *Font.TypefaceFontName.ToString());
			}
			if (const UObject* FontObject = Font.FontObject)
			{
				Out += FString::Printf(TEXT(" @%s"), *FontObject->GetPathName());
			}
			return Out;
		}

		FString FormatBrush(const FSlateBrush& Brush, bool bIncludeStyle)
		{
			if (!bIncludeStyle)
			{
				return FString();
			}

			FString Out;
			if (const UObject* Resource = Brush.GetResourceObject())
			{
				Out = Resource->GetPathName();
			}
			// ResourceName 在 5.7 是 protected，公开访问器是 GetResourceName()
			else if (!Brush.GetResourceName().IsNone())
			{
				Out = Brush.GetResourceName().ToString();
			}

			if (Out.IsEmpty())
			{
				return FString();
			}

			return FString::Printf(TEXT("%s %s"), *Out, *ColorToHex(Brush.TintColor.GetSpecifiedColor()));
		}

		FString FormatStruct(const FStructProperty* StructProp, const void* ValuePtr, bool bIncludeStyle)
		{
			const FString StructName = StructProp->Struct ? StructProp->Struct->GetName() : FString();

			// 用结构名分派而不是逐类 Cast 到 C++ 类型：结构体的存储布局由反射保证，
			// 名字对不上就返回空串，不会因为引擎改名而编译失败。
			if (StructName == TEXT("SlateColor"))
			{
				const FSlateColor* Color = static_cast<const FSlateColor*>(ValuePtr);
				return Color->IsColorSpecified() ? ColorToHex(Color->GetSpecifiedColor()) : FString(TEXT("foreground"));
			}
			if (StructName == TEXT("LinearColor"))
			{
				return ColorToHex(*static_cast<const FLinearColor*>(ValuePtr));
			}
			if (StructName == TEXT("Color"))
			{
				const FColor* Color = static_cast<const FColor*>(ValuePtr);
				return FString::Printf(TEXT("#%02X%02X%02X%02X"), Color->R, Color->G, Color->B, Color->A);
			}
			if (StructName == TEXT("SlateFontInfo"))
			{
				return FormatFont(*static_cast<const FSlateFontInfo*>(ValuePtr));
			}
			if (StructName == TEXT("SlateBrush"))
			{
				return FormatBrush(*static_cast<const FSlateBrush*>(ValuePtr), bIncludeStyle);
			}
			if (StructName == TEXT("Margin"))
			{
				return FormatMargin(*static_cast<const FMargin*>(ValuePtr));
			}
			if (StructName == TEXT("Anchors"))
			{
				return FormatAnchors(*static_cast<const FAnchors*>(ValuePtr));
			}
			if (StructName == TEXT("Vector2D"))
			{
				return FormatVector2D(*static_cast<const FVector2D*>(ValuePtr));
			}
			if (StructName == TEXT("AnchorData"))
			{
				// UCanvasPanelSlot::LayoutData：锚点 + 相对锚点的偏移 + 锚点内的对齐。
				// 三件必须一起看才有意义（只报 offsets 会让人以为那是绝对坐标）。
				const uint8* Base = static_cast<const uint8*>(ValuePtr);
				const FStructProperty* AnchorsProp = FindFProperty<FStructProperty>(StructProp->Struct, TEXT("Anchors"));
				const FStructProperty* OffsetsProp = FindFProperty<FStructProperty>(StructProp->Struct, TEXT("Offsets"));
				const FStructProperty* AlignmentProp = FindFProperty<FStructProperty>(StructProp->Struct, TEXT("Alignment"));

				TArray<FString> Parts;
				if (AnchorsProp)
				{
					Parts.Add(FString::Printf(TEXT("anchors=%s"), *FormatStruct(AnchorsProp, AnchorsProp->ContainerPtrToValuePtr<void>(Base), bIncludeStyle)));
				}
				if (OffsetsProp)
				{
					Parts.Add(FString::Printf(TEXT("offsets=%s"), *FormatStruct(OffsetsProp, OffsetsProp->ContainerPtrToValuePtr<void>(Base), bIncludeStyle)));
				}
				if (AlignmentProp)
				{
					Parts.Add(FString::Printf(TEXT("align=%s"), *FormatStruct(AlignmentProp, AlignmentProp->ContainerPtrToValuePtr<void>(Base), bIncludeStyle)));
				}
				return FString::Join(Parts, TEXT(" "));
			}

			return FString();
		}

		/** 把单个属性格式化成短字符串；返回空串表示"这个类型不导出"。 */
		FString FormatProperty(const FProperty* Prop, const void* ValuePtr, bool bIncludeStyle)
		{
			if (Prop == nullptr || ValuePtr == nullptr)
			{
				return FString();
			}

			if (const FTextProperty* TextProp = CastField<FTextProperty>(Prop))
			{
				return TextProp->GetPropertyValue(ValuePtr).ToString();
			}
			if (const FStrProperty* StrProp = CastField<FStrProperty>(Prop))
			{
				return StrProp->GetPropertyValue(ValuePtr);
			}
			if (const FNameProperty* NameProp = CastField<FNameProperty>(Prop))
			{
				return NameProp->GetPropertyValue(ValuePtr).ToString();
			}
			if (const FBoolProperty* BoolProp = CastField<FBoolProperty>(Prop))
			{
				return BoolProp->GetPropertyValue(ValuePtr) ? TEXT("true") : TEXT("false");
			}
			if (const FIntProperty* IntProp = CastField<FIntProperty>(Prop))
			{
				return FString::FromInt(IntProp->GetPropertyValue(ValuePtr));
			}
			if (const FFloatProperty* FloatProp = CastField<FFloatProperty>(Prop))
			{
				return FString::SanitizeFloat(FloatProp->GetPropertyValue(ValuePtr));
			}
			if (const FDoubleProperty* DoubleProp = CastField<FDoubleProperty>(Prop))
			{
				return FString::SanitizeFloat(DoubleProp->GetPropertyValue(ValuePtr));
			}
			if (const FByteProperty* ByteProp = CastField<FByteProperty>(Prop))
			{
				const int32 Raw = ByteProp->GetPropertyValue(ValuePtr);
				return ByteProp->Enum ? ByteProp->Enum->GetNameStringByValue(Raw) : FString::FromInt(Raw);
			}
			if (const FEnumProperty* EnumProp = CastField<FEnumProperty>(Prop))
			{
				const FNumericProperty* Underlying = EnumProp->GetUnderlyingProperty();
				const int64 Raw = Underlying ? Underlying->GetSignedIntPropertyValue(ValuePtr) : 0;
				return EnumProp->GetEnum() ? EnumProp->GetEnum()->GetNameStringByValue(Raw) : FString::FromInt(static_cast<int32>(Raw));
			}
			if (const FObjectPropertyBase* ObjectProp = CastField<FObjectPropertyBase>(Prop))
			{
				const UObject* Object = ObjectProp->GetObjectPropertyValue(ValuePtr);
				return Object ? Object->GetPathName() : FString(TEXT("none"));
			}
			if (const FStructProperty* StructProp = CastField<FStructProperty>(Prop))
			{
				return FormatStruct(StructProp, ValuePtr, bIncludeStyle);
			}

			return FString();
		}

		// ── 属性白名单 ────────────────────────────────────────────────
		//
		// 只导"写逻辑时真的会用到的"属性。控件上的 Style/State 结构体一旦全量序列化，
		// 单个按钮就能输出上千字符，反而淹没有效信息。
		// 键是类名，按继承链合并（WBP 子类的类名是用户命名，所以必须向上找原生基类）。
		const TMap<FName, TArray<FName>>& PropertyAllowList()
		{
			static const TMap<FName, TArray<FName>> List = {
				{ TEXT("Widget"), {
					TEXT("Visibility"), TEXT("RenderOpacity"), TEXT("ToolTipText"), TEXT("Cursor"), TEXT("Clipping")
				} },
				{ TEXT("TextBlock"), {
					TEXT("Text"), TEXT("ColorAndOpacity"), TEXT("Font"), TEXT("Justification"),
					TEXT("AutoWrapText"), TEXT("ShadowOffset"), TEXT("ShadowColorAndOpacity")
				} },
				{ TEXT("RichTextBlock"), { TEXT("Text"), TEXT("DefaultTextStyleOverride") } },
				{ TEXT("Image"), { TEXT("Brush"), TEXT("ColorAndOpacity") } },
				{ TEXT("Button"), { TEXT("BackgroundColor"), TEXT("IsFocusable") } },
				{ TEXT("ProgressBar"), { TEXT("Percent"), TEXT("FillColorAndOpacity"), TEXT("BarFillType") } },
				{ TEXT("Slider"), { TEXT("Value"), TEXT("MinValue"), TEXT("MaxValue"), TEXT("Orientation") } },
				{ TEXT("CheckBox"), { TEXT("IsChecked"), TEXT("IsFocusable") } },
				{ TEXT("EditableText"), { TEXT("Text"), TEXT("HintText"), TEXT("IsReadOnly") } },
				{ TEXT("Border"), { TEXT("BrushColor"), TEXT("Padding") } },
				{ TEXT("SizeBox"), {
					TEXT("WidthOverride"), TEXT("HeightOverride"), TEXT("MinDesiredWidth"), TEXT("MinDesiredHeight"),
					TEXT("MaxDesiredWidth"), TEXT("MaxDesiredHeight")
				} },
				{ TEXT("WidgetSwitcher"), { TEXT("ActiveWidgetIndex") } },
				{ TEXT("ScrollBox"), { TEXT("Orientation"), TEXT("ScrollBarVisibility") } },
				{ TEXT("ListView"), { TEXT("EntryWidgetClass") } },
				{ TEXT("TileView"), { TEXT("EntryWidgetClass") } },
			};
			return List;
		}

		/** 槽位上"导了也没用"的属性：父指针/宿主指针会把整棵树的路径重复写进每个节点。 */
		bool ShouldSkipSlotProperty(const FProperty* Prop)
		{
			static const TSet<FName> Skip = {
				TEXT("Parent"), TEXT("Content"), TEXT("Slot"), TEXT("Widget")
			};
			return Skip.Contains(Prop->GetFName());
		}

		/** 按继承链合并白名单，收集该类实际拥有的可导出属性。 */
		void CollectAllowedProperties(UClass* WidgetClass, TSet<FName>& OutNames)
		{
			const TMap<FName, TArray<FName>>& AllowList = PropertyAllowList();
			for (UClass* Current = WidgetClass; Current != nullptr; Current = Current->GetSuperClass())
			{
				if (const TArray<FName>* Names = AllowList.Find(Current->GetFName()))
				{
					OutNames.Append(*Names);
				}
			}
		}

		TSharedPtr<FJsonObject> DumpWidgetProperties(UWidget* Widget, const FExportOptions& Options)
		{
			TSharedPtr<FJsonObject> Props = MakeShared<FJsonObject>();
			if (Widget == nullptr)
			{
				return Props;
			}

			TSet<FName> Allowed;
			CollectAllowedProperties(Widget->GetClass(), Allowed);

			for (const FName& PropName : Allowed)
			{
				const FProperty* Prop = FindFProperty<FProperty>(Widget->GetClass(), PropName);
				if (Prop == nullptr)
				{
					// 该版本没有这个属性（例如引擎改名）：静默跳过，不要把它当成错误。
					continue;
				}

				const FString Value = FormatProperty(Prop, Prop->ContainerPtrToValuePtr<void>(Widget), Options.bIncludeStyle);
				if (!Value.IsEmpty())
				{
					Props->SetStringField(PropName.ToString(), Value);
				}
			}

			return Props;
		}

		TSharedPtr<FJsonObject> DumpSlotProperties(UPanelSlot* Slot, const FExportOptions& Options)
		{
			TSharedPtr<FJsonObject> Props = MakeShared<FJsonObject>();
			if (Slot == nullptr)
			{
				return Props;
			}

			// 槽位对象很小且没有 Style 之类的重结构体，直接全量导出（跳过指针字段）：
			// 这样锚点/行列/内边距/对齐这些"代码里看不到的布局事实"不会因为漏配白名单而丢失。
			for (TFieldIterator<FProperty> It(Slot->GetClass()); It; ++It)
			{
				const FProperty* Prop = *It;
				if (Prop == nullptr || ShouldSkipSlotProperty(Prop))
				{
					continue;
				}

				const FString Value = FormatProperty(Prop, Prop->ContainerPtrToValuePtr<void>(Slot), Options.bIncludeStyle);
				if (!Value.IsEmpty())
				{
					Props->SetStringField(Prop->GetName(), Value);
				}
			}

			return Props;
		}

		// ── BindWidget 反查 ──────────────────────────────────────────

		/**
		 * 原生父类上声明的 BindWidget 属性 → 属性名索引。
		 * 这是"WBP ↔ C++"唯一的机器可读对应关系：控件名与属性名同名才绑得上，
		 * 所以两侧名字对不上时会静默变成空指针 —— 正是 agent 最容易踩的坑。
		 */
		void CollectBindWidgetProperties(UClass* NativeClass, TMap<FName, TSharedPtr<FJsonObject>>& Out)
		{
			if (NativeClass == nullptr)
			{
				return;
			}

			for (TFieldIterator<FObjectPropertyBase> It(NativeClass, EFieldIteratorFlags::IncludeSuper); It; ++It)
			{
				FObjectPropertyBase* Prop = *It;
				if (Prop == nullptr)
				{
					continue;
				}

				const bool bRequired = Prop->HasMetaData(TEXT("BindWidget"));
				const bool bOptional = Prop->HasMetaData(TEXT("BindWidgetOptional"));
				if (!bRequired && !bOptional)
				{
					continue;
				}

				TSharedPtr<FJsonObject> Info = MakeShared<FJsonObject>();
				Info->SetStringField(TEXT("property"), Prop->GetName());
				Info->SetStringField(TEXT("type"), Prop->GetCPPType());
				Info->SetBoolField(TEXT("optional"), bOptional);
				Out.Add(Prop->GetFName(), Info);
			}
		}

		// ── 树遍历 ───────────────────────────────────────────────────

		struct FBuildContext
		{
			const FExportOptions* Options = nullptr;
			const TMap<FName, TSharedPtr<FJsonObject>>* Bindings = nullptr;
			TSet<FName> UsedBindings;
			TArray<FString> Warnings;
			TArray<FString> Outline;
			int32 WidgetCount = 0;
		};

		FString BuildOutlineSuffix(const TSharedPtr<FJsonObject>& Props, const TSharedPtr<FJsonObject>& SlotProps)
		{
			TArray<FString> Parts;

			FString Text;
			if (Props.IsValid() && Props->TryGetStringField(TEXT("Text"), Text) && !Text.IsEmpty())
			{
				Parts.Add(FString::Printf(TEXT("\"%s\""), *Text.Replace(TEXT("\n"), TEXT("\\n"))));
			}

			FString Font;
			if (Props.IsValid() && Props->TryGetStringField(TEXT("Font"), Font) && !Font.IsEmpty())
			{
				Parts.Add(FString::Printf(TEXT("font=%s"), *Font));
			}

			FString Brush;
			if (Props.IsValid() && Props->TryGetStringField(TEXT("Brush"), Brush) && !Brush.IsEmpty())
			{
				Parts.Add(FString::Printf(TEXT("brush=%s"), *Brush));
			}

			FString Visibility;
			if (Props.IsValid() && Props->TryGetStringField(TEXT("Visibility"), Visibility) && Visibility != TEXT("Visible"))
			{
				Parts.Add(FString::Printf(TEXT("vis=%s"), *Visibility));
			}

			FString LayoutData;
			if (SlotProps.IsValid() && SlotProps->TryGetStringField(TEXT("LayoutData"), LayoutData) && !LayoutData.IsEmpty())
			{
				Parts.Add(LayoutData);
			}

			FString Padding;
			if (SlotProps.IsValid() && SlotProps->TryGetStringField(TEXT("Padding"), Padding) && !Padding.IsEmpty())
			{
				Parts.Add(FString::Printf(TEXT("pad=%s"), *Padding));
			}

			return Parts.IsEmpty() ? FString() : FString::Printf(TEXT("  {%s}"), *FString::Join(Parts, TEXT(" ")));
		}

		TSharedPtr<FJsonObject> BuildWidgetNode(UWidget* Widget, int32 Depth, FBuildContext& Ctx)
		{
			if (Widget == nullptr)
			{
				return nullptr;
			}

			Ctx.WidgetCount++;

			TSharedPtr<FJsonObject> Node = MakeShared<FJsonObject>();
			Node->SetStringField(TEXT("name"), Widget->GetName());
			Node->SetStringField(TEXT("class"), Widget->GetClass()->GetName());

			// 槽位：父容器决定的布局事实（锚点/对齐/内边距/行列）。
			if (Ctx.Options->bIncludeSlot)
			{
				if (UPanelSlot* Slot = Widget->Slot)
				{
					Node->SetStringField(TEXT("slotClass"), Slot->GetClass()->GetName());
					Node->SetObjectField(TEXT("slot"), DumpSlotProperties(Slot, *Ctx.Options));
				}
			}

			TSharedPtr<FJsonObject> Props = DumpWidgetProperties(Widget, *Ctx.Options);
			if (Props->Values.Num() > 0)
			{
				Node->SetObjectField(TEXT("props"), Props);
			}

			// BindWidget 反查：控件名与原生属性同名才算绑上。
			FString BoundLabel;
			if (Ctx.Options->bIncludeBindings && Ctx.Bindings != nullptr)
			{
				if (const TSharedPtr<FJsonObject>* Info = Ctx.Bindings->Find(Widget->GetFName()))
				{
					Node->SetObjectField(TEXT("boundTo"), *Info);
					Ctx.UsedBindings.Add(Widget->GetFName());

					FString PropertyName;
					(*Info)->TryGetStringField(TEXT("property"), PropertyName);
					BoundLabel = FString::Printf(TEXT(" -> %s"), *PropertyName);
				}
			}

			if (Ctx.Options->bIncludeOutline)
			{
				TSharedPtr<FJsonObject> SlotProps = nullptr;
				// Values 存的是 FJsonValue，AsObject 要作用在 FJsonValue 上（不是 FJsonObject）
				if (const TSharedPtr<FJsonValue>* Found = Node->Values.Find(TEXT("slot")))
				{
					if (Found && Found->IsValid())
					{
						SlotProps = (*Found)->AsObject();
					}
				}

				Ctx.Outline.Add(FString::Printf(TEXT("%s%s %s%s%s"),
				                               *FString::ChrN(Depth * 2, TEXT(' ')),
				                               *Widget->GetClass()->GetName(),
				                               *Widget->GetName(),
				                               *BoundLabel,
				                               *BuildOutlineSuffix(Props, SlotProps)));
			}

			// 子节点：UMG 里所有容器都是 UPanelWidget（UContentWidget 也是它的子类），
			// 所以"单一内容"和"多子节点"可以走同一条遍历路径，不需要按类分支。
			if (UPanelWidget* Panel = Cast<UPanelWidget>(Widget))
			{
				const int32 ChildCount = Panel->GetChildrenCount();
				if (ChildCount > 0)
				{
					if (Depth >= Ctx.Options->MaxDepth)
					{
						Ctx.Warnings.Add(FString::Printf(
							TEXT("控件 %s 达到最大深度 %d，其 %d 个子控件未导出"), *Widget->GetName(), Ctx.Options->MaxDepth, ChildCount));
					}
					else
					{
						TArray<TSharedPtr<FJsonValue>> Children;
						for (int32 Index = 0; Index < ChildCount; ++Index)
						{
							if (TSharedPtr<FJsonObject> Child = BuildWidgetNode(Panel->GetChildAt(Index), Depth + 1, Ctx))
							{
								Children.Add(MakeShared<FJsonValueObject>(Child));
							}
						}
						Node->SetArrayField(TEXT("children"), Children);
					}
				}
			}

			return Node;
		}

		FString NormalizeObjectPath(const FString& InPath)
		{
			FString Path = InPath.TrimStartAndEnd();
			int32 SlashIndex = INDEX_NONE;
			if (Path.FindLastChar(TEXT('/'), SlashIndex))
			{
				const FString AssetName = Path.Mid(SlashIndex + 1);
				if (!AssetName.Contains(TEXT(".")))
				{
					return Path + TEXT(".") + AssetName;
				}
			}
			return Path;
		}

		UWidgetBlueprint* LoadWidgetBlueprintAsset(const FString& InPath, FString& OutError)
		{
			const FString FullPath = NormalizeObjectPath(InPath);
			UObject* Asset = LoadObject<UObject>(nullptr, *FullPath);
			if (Asset == nullptr)
			{
				OutError = FString::Printf(TEXT("资产加载失败: %s"), *FullPath);
				return nullptr;
			}

			UWidgetBlueprint* WidgetBlueprint = Cast<UWidgetBlueprint>(Asset);
			if (WidgetBlueprint == nullptr)
			{
				OutError = FString::Printf(TEXT("资产不是 WidgetBlueprint: %s（实际类型 %s）"),
				                           *FullPath, *Asset->GetClass()->GetName());
				return nullptr;
			}

			return WidgetBlueprint;
		}
	} // namespace

	bool ExportWidgetBlueprint(const FString& ObjectPath, const FExportOptions& Options,
	                           TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		OutData = MakeShared<FJsonObject>();

		FString LoadError;
		UWidgetBlueprint* WidgetBlueprint = LoadWidgetBlueprintAsset(ObjectPath, LoadError);
		if (WidgetBlueprint == nullptr)
		{
			OutError = LoadError;
			return false;
		}

		if (WidgetBlueprint->WidgetTree == nullptr)
		{
			OutError = FString::Printf(TEXT("%s 没有控件树（可能是纯 C++ 的 UserWidget 子类）"), *ObjectPath);
			return false;
		}

		FBuildContext Ctx;
		Ctx.Options = &Options;

		// 原生父类：BindWidget 属性声明在 WBP 的原生基类上。
		// 用 ParentClass 而不是 GeneratedClass->GetSuperClass()：后者依赖蓝图已编译，
		// 而"刚改过 C++ 还没重编"时正是最需要看这份导出的时刻。
		UClass* NativeParent = WidgetBlueprint->ParentClass.Get();

		TMap<FName, TSharedPtr<FJsonObject>> Bindings;
		if (Options.bIncludeBindings)
		{
			CollectBindWidgetProperties(NativeParent, Bindings);
			Ctx.Bindings = &Bindings;
		}

		TSharedPtr<FJsonObject> RootNode = BuildWidgetNode(WidgetBlueprint->WidgetTree->RootWidget, 0, Ctx);
		if (!RootNode.IsValid())
		{
			OutError = FString::Printf(TEXT("%s 的控件树为空"), *ObjectPath);
			return false;
		}

		OutData->SetStringField(TEXT("objectPath"), ObjectPath);
		OutData->SetStringField(TEXT("parentClass"), NativeParent ? NativeParent->GetPathName() : FString());
		OutData->SetObjectField(TEXT("rootWidget"), RootNode);
		OutData->SetNumberField(TEXT("widgetCount"), Ctx.WidgetCount);

		if (Options.bIncludeBindings)
		{
			// 绑定的两头都要报：声明了但控件树里没有同名控件 = 运行时一定为 nullptr，
			// 这类问题在编辑器里不打开编译窗口是看不出来的。
			TArray<TSharedPtr<FJsonValue>> BindingList;
			for (const TPair<FName, TSharedPtr<FJsonObject>>& Pair : Bindings)
			{
				TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
				Entry->SetObjectField(TEXT("declaration"), Pair.Value);
				Entry->SetStringField(TEXT("widgetName"), Pair.Key.ToString());
				const bool bMatched = Ctx.UsedBindings.Contains(Pair.Key);
				Entry->SetBoolField(TEXT("matched"), bMatched);
				BindingList.Add(MakeShared<FJsonValueObject>(Entry));

				if (!bMatched)
				{
					Ctx.Warnings.Add(FString::Printf(
						TEXT("BindWidget 属性 %s 在控件树里找不到同名控件（运行时会拿到 nullptr）"), *Pair.Key.ToString()));
				}
			}
			OutData->SetArrayField(TEXT("bindings"), BindingList);
		}

		if (Options.bIncludeOutline)
		{
			OutData->SetStringField(TEXT("outline"), FString::Join(Ctx.Outline, TEXT("\n")));
		}

		TArray<TSharedPtr<FJsonValue>> Warnings;
		for (const FString& Warning : Ctx.Warnings)
		{
			Warnings.Add(MakeShared<FJsonValueString>(Warning));
			UE_LOG(LogAgentWidgetTree, Warning, TEXT("%s: %s"), *ObjectPath, *Warning);
		}
		OutData->SetArrayField(TEXT("warnings"), Warnings);

		return true;
	}

	bool ExportWidgetBlueprintsUnder(const FString& FolderPath, const FExportOptions& Options,
	                                 TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		OutData = MakeShared<FJsonObject>();

		TArray<FString> AssetPaths;
		if (FAssetRegistryModule* AssetRegistryModule = FModuleManager::GetModulePtr<FAssetRegistryModule>(TEXT("AssetRegistry")))
		{
			FARFilter Filter;
			Filter.PackagePaths.Add(FName(*FolderPath));
			Filter.bRecursivePaths = true;
			Filter.ClassPaths.Add(UWidgetBlueprint::StaticClass()->GetClassPathName());

			TArray<FAssetData> Assets;
			AssetRegistryModule->Get().GetAssets(Filter, Assets);
			for (const FAssetData& Asset : Assets)
			{
				AssetPaths.Add(Asset.GetObjectPathString());
			}
		}

		// 目录里没有 WBP 时退一步按单资产处理：agent 常常只给到 /Game/UI/WBP_Foo 而不带 .WBP_Foo，
		// 直接报"目录为空"会把一个可解析的路径判死。
		if (AssetPaths.IsEmpty())
		{
			return ExportWidgetBlueprint(FolderPath, Options, OutData, OutError);
		}

		AssetPaths.Sort();

		TArray<TSharedPtr<FJsonValue>> Items;
		TArray<TSharedPtr<FJsonValue>> Errors;
		int32 ExportedCount = 0;

		for (const FString& AssetPath : AssetPaths)
		{
			if (ExportedCount >= Options.Limit)
			{
				Errors.Add(MakeShared<FJsonValueString>(FString::Printf(
					TEXT("达到 limit=%d，其余 %d 个 WBP 未导出"), Options.Limit, AssetPaths.Num() - ExportedCount)));
				break;
			}

			TSharedPtr<FJsonObject> Item;
			FString ItemError;
			if (ExportWidgetBlueprint(AssetPath, Options, Item, ItemError))
			{
				Items.Add(MakeShared<FJsonValueObject>(Item));
				++ExportedCount;
			}
			else
			{
				Errors.Add(MakeShared<FJsonValueString>(FString::Printf(TEXT("%s: %s"), *AssetPath, *ItemError)));
			}
		}

		OutData->SetStringField(TEXT("folderPath"), FolderPath);
		OutData->SetNumberField(TEXT("foundCount"), AssetPaths.Num());
		OutData->SetNumberField(TEXT("exportedCount"), Items.Num());
		OutData->SetArrayField(TEXT("widgetBlueprints"), Items);
		OutData->SetArrayField(TEXT("errors"), Errors);

		return Items.Num() > 0;
	}
}
