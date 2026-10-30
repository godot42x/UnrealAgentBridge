#include "Widget/WidgetTreeWriter.h"

#include "Blueprint/UserWidget.h"
#include "Blueprint/WidgetTree.h"
#include "Components/CanvasPanel.h"
#include "Components/PanelWidget.h"
#include "Components/Widget.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Engine/Blueprint.h"
#include "Kismet2/CompilerResultsLog.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Logging/TokenizedMessage.h"
#include "Misc/PackageName.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UnrealType.h"
#include "Widget/WidgetTreeSchema.h"
#include "WidgetBlueprint.h"

namespace AgentWidgetTreeWriter
{
	namespace
	{
		constexpr int32 MaxTreeDepth = 64;

		FString JoinPath(const FString& Parent, const FString& Child)
		{
			return Parent.IsEmpty() ? Child : (Parent + TEXT("/") + Child);
		}

		/** 从真实树遍历取控件，不读 WidgetTree::AllWidgets ——
		 *  后者是编辑期缓存，RemoveWidget 不会同步清理，会话内可能残留已删除控件。 */
		void CollectTreeWidgets(const UWidgetTree* Tree, TArray<UWidget*>& Out)
		{
			Out.Reset();
			if (Tree)
			{
				Tree->GetAllWidgets(Out);
			}
		}

		UWidget* FindChildByName(const UPanelWidget* Panel, const FString& Name)
		{
			if (!Panel || Name.IsEmpty())
			{
				return nullptr;
			}
			for (int32 Index = 0; Index < Panel->GetChildrenCount(); ++Index)
			{
				UWidget* Child = Panel->GetChildAt(Index);
				if (Child && Child->GetName() == Name)
				{
					return Child;
				}
			}
			return nullptr;
		}

		TArray<UWidget*> GetChildren(const UPanelWidget* Panel)
		{
			return Panel ? Panel->GetAllChildren() : TArray<UWidget*>();
		}

		/**
		 * 给新控件登记稳定 GUID。
		 *
		 * 不做这一步的后果：UMG 编译器在 "已从磁盘加载" 分支里会校验
		 * WidgetVariableNameToGuidMap 是否覆盖所有 source widget（WidgetBlueprintCompiler.cpp:794），
		 * 缺失就 ensureAlwaysMsgf("Widget [%s] was added but did not get a GUID")。
		 * 它是 ensure 而非硬失败，所以资产照样能编译成 UpToDate —— 但日志里会持续刷
		 * ensure，且属性绑定/diff 都拿不到稳定 ID。这是"表面成功、日志脏"的典型形态。
		 *
		 * 只走引擎自己的入口（OnVariableAdded），不直接往 map 里塞 GUID：
		 * 那个函数同时负责 Modify()，手写会漏掉事务标记。
		 */
		void RegisterWidgetGuid(UWidgetBlueprint* Blueprint, UWidget* Widget)
		{
			if (!Blueprint || !Widget)
			{
				return;
			}
			const FName Name = Widget->GetFName();
			if (!Blueprint->WidgetVariableNameToGuidMap.Contains(Name))
			{
				Blueprint->OnVariableAdded(Name);
			}
		}

		void UnregisterWidgetGuid(UWidgetBlueprint* Blueprint, const FName& Name)
		{
			if (Blueprint && Blueprint->WidgetVariableNameToGuidMap.Contains(Name))
			{
				Blueprint->OnVariableRemoved(Name);
			}
		}
	}

	// ── 类解析 ──────────────────────────────────────────────────────

	bool ResolveWidgetClass(const FString& InName, TSubclassOf<UWidget>& Out, FString& OutError)
	{
		const FString Name = InName.TrimStartAndEnd();
		if (Name.IsEmpty())
		{
			OutError = TEXT("class 为空");
			return false;
		}

		UClass* Found = nullptr;
		if (Name.StartsWith(TEXT("/")))
		{
			Found = LoadObject<UClass>(nullptr, *Name);
		}
		if (!Found)
		{
			Found = FindFirstObject<UClass>(*Name, EFindFirstObjectOptions::NativeFirst);
		}
		if (!Found && Name.StartsWith(TEXT("U")))
		{
			// 允许传 UCanvasPanel 这类带前缀的名字
			Found = FindFirstObject<UClass>(*Name.RightChop(1), EFindFirstObjectOptions::NativeFirst);
		}
		if (!Found && !Name.StartsWith(TEXT("U")))
		{
			Found = FindFirstObject<UClass>(*(TEXT("U") + Name), EFindFirstObjectOptions::NativeFirst);
		}

		if (!Found)
		{
			OutError = FString::Printf(
				TEXT("找不到控件类「%s」。若是新写的 C++ 控件类，必须先完成 UHT 编译并重启编辑器")
				TEXT("（Live Coding 不会把新增 UCLASS 的反射信息带入当前进程）；")
				TEXT("若要实例化某个 WBP，传它的生成类路径 /Game/UI/WBP_X.WBP_X_C"), *Name);
			return false;
		}
		if (!Found->IsChildOf(UWidget::StaticClass()))
		{
			OutError = FString::Printf(TEXT("「%s」不是 UWidget 派生类，不能作为控件"), *Name);
			return false;
		}
		if (Found->HasAnyClassFlags(CLASS_Abstract))
		{
			OutError = FString::Printf(TEXT("「%s」是抽象类，不能实例化"), *Name);
			return false;
		}

		Out = Found;
		return true;
	}

	// ── 树解析 ──────────────────────────────────────────────────────

	bool ParseNodeSpec(const TSharedPtr<FJsonObject>& Json, TSharedPtr<FNodeSpec>& Out, FString& OutError, int32 Depth)
	{
		if (!Json.IsValid())
		{
			OutError = TEXT("节点必须是 JSON 对象");
			return false;
		}
		if (Depth > MaxTreeDepth)
		{
			OutError = FString::Printf(TEXT("控件树嵌套超过 %d 层，疑似循环引用"), MaxTreeDepth);
			return false;
		}

		Out = MakeShared<FNodeSpec>();
		Json->TryGetStringField(TEXT("name"), Out->Name);
		Json->TryGetStringField(TEXT("class"), Out->ClassName);

		if (!Out->ClassName.IsEmpty())
		{
			FString ClassError;
			if (!ResolveWidgetClass(Out->ClassName, Out->WidgetClass, ClassError))
			{
				OutError = FString::Printf(TEXT("节点「%s」: %s"), Out->Name.IsEmpty() ? TEXT("(root)") : *Out->Name, *ClassError);
				return false;
			}
		}

		if (const TSharedPtr<FJsonObject>* SlotObject = nullptr; Json->TryGetObjectField(TEXT("slot"), SlotObject) && SlotObject)
		{
			Out->SlotSpec = *SlotObject;
		}
		if (const TSharedPtr<FJsonObject>* PropsObject = nullptr; Json->TryGetObjectField(TEXT("props"), PropsObject) && PropsObject)
		{
			Out->PropsSpec = *PropsObject;
		}

		const TArray<TSharedPtr<FJsonValue>>* Children = nullptr;
		if (Json->TryGetArrayField(TEXT("children"), Children) && Children)
		{
			for (const TSharedPtr<FJsonValue>& ChildValue : *Children)
			{
				const TSharedPtr<FJsonObject> ChildObject = ChildValue.IsValid() ? ChildValue->AsObject() : nullptr;
				TSharedPtr<FNodeSpec> ChildSpec;
				FString ChildError;
				if (!ParseNodeSpec(ChildObject, ChildSpec, ChildError, Depth + 1))
				{
					OutError = ChildError;
					return false;
				}
				Out->Children.Add(ChildSpec);
			}
		}
		return true;
	}

	UWidgetBlueprint* LoadWidgetBlueprint(const FString& ObjectPath, FString& OutError)
	{
		if (ObjectPath.IsEmpty())
		{
			OutError = TEXT("缺少 objectPath");
			return nullptr;
		}

		FString Path = ObjectPath;
		if (!Path.Contains(TEXT(".")))
		{
			// /Game/UI/WBP_X → /Game/UI/WBP_X.WBP_X
			Path = Path + TEXT(".") + FPackageName::GetLongPackageAssetName(Path);
		}

		UObject* Loaded = LoadObject<UObject>(nullptr, *Path);
		if (!Loaded)
		{
			OutError = FString::Printf(
				TEXT("加载失败: %s（确认资产存在且是 WidgetBlueprint；路径形如 /Game/UI/WBP_Foo.WBP_Foo）"), *Path);
			return nullptr;
		}

		UWidgetBlueprint* Blueprint = Cast<UWidgetBlueprint>(Loaded);
		if (!Blueprint)
		{
			OutError = FString::Printf(TEXT("%s 是 %s，不是 WidgetBlueprint"), *Path, *Loaded->GetClass()->GetName());
			return nullptr;
		}
		if (!Blueprint->WidgetTree)
		{
			OutError = FString::Printf(TEXT("%s 没有 WidgetTree（资产可能损坏或来自旧版本引擎）"), *Path);
			return nullptr;
		}
		return Blueprint;
	}

	// ── 根控件 ──────────────────────────────────────────────────────

	bool EnsureRootWidget(UWidgetBlueprint* Blueprint, TSubclassOf<UWidget> RootClass, FString& OutRootName, FString& OutError)
	{
		if (!Blueprint || !Blueprint->WidgetTree)
		{
			OutError = TEXT("WidgetBlueprint 或 WidgetTree 为空");
			return false;
		}

		UWidgetTree* Tree = Blueprint->WidgetTree;
		if (Tree->RootWidget)
		{
			if (RootClass && !Tree->RootWidget->IsA(RootClass))
			{
				OutError = FString::Printf(
					TEXT("已有根控件 %s（%s）与要求的 %s 不一致。要换根请传 replaceRoot=true（会丢弃现有子树）"),
					*Tree->RootWidget->GetName(), *Tree->RootWidget->GetClass()->GetName(), *RootClass->GetName());
				return false;
			}
			OutRootName = Tree->RootWidget->GetName();
			return true;
		}

		const TSubclassOf<UWidget> EffectiveClass = RootClass ? RootClass : TSubclassOf<UWidget>(UCanvasPanel::StaticClass());
		UWidget* Root = Tree->ConstructWidget<UWidget>(EffectiveClass, NAME_None);
		if (!Root)
		{
			OutError = FString::Printf(TEXT("创建根控件失败（类 %s）"), *EffectiveClass->GetName());
			return false;
		}
		Tree->RootWidget = Root;
		RegisterWidgetGuid(Blueprint, Root);
		OutRootName = Root->GetName();
		return true;
	}

	// ── dryRun：纯比对 ──────────────────────────────────────────────

	namespace
	{
		struct FDiffAccumulator
		{
			TArray<FString> Added;
			TArray<FString> Updated;
			TArray<FString> Removed;
			TArray<FString> ClassMismatch;
			bool bHasExistingRoot = false;
		};

		void DiffNode(const UPanelWidget* Parent, const FNodeSpec& Spec, const FString& Path, FDiffAccumulator& Acc)
		{
			const UWidget* Existing = FindChildByName(Parent, Spec.Name);
			if (!Existing)
			{
				Acc.Added.Add(Path);
				// 新建节点的整棵子树都是新增
				for (const TSharedPtr<FNodeSpec>& Child : Spec.Children)
				{
					if (Child.IsValid())
					{
						const FString ChildPath = JoinPath(Path, Child->Name);
						Acc.Added.Add(ChildPath);
						DiffNode(nullptr, *Child, ChildPath, Acc);
					}
				}
				return;
			}

			if (Spec.WidgetClass && !Existing->IsA(Spec.WidgetClass))
			{
				Acc.ClassMismatch.Add(FString::Printf(TEXT("%s: 现有 %s，要求 %s"),
					*Path, *Existing->GetClass()->GetName(), *Spec.WidgetClass->GetName()));
			}
			if (Spec.PropsSpec.IsValid() || Spec.SlotSpec.IsValid())
			{
				Acc.Updated.Add(Path);
			}

			const UPanelWidget* AsPanel = Cast<UPanelWidget>(Existing);
			if (AsPanel)
			{
				for (const TSharedPtr<FNodeSpec>& Child : Spec.Children)
				{
					if (Child.IsValid())
					{
						DiffNode(AsPanel, *Child, JoinPath(Path, Child->Name), Acc);
					}
				}
			}
		}
	}

	bool DiffTree(const UWidgetBlueprint* Blueprint, const FNodeSpec& Spec, bool bPrune,
	              TSharedPtr<FJsonObject>& OutDiff, TArray<FString>& OutWarnings, FString& OutError,
	              const FString& ContainerName)
	{
		if (!Blueprint || !Blueprint->WidgetTree)
		{
			OutError = TEXT("WidgetTree 为空");
			return false;
		}

		const UWidgetTree* Tree = Blueprint->WidgetTree;
		FDiffAccumulator Acc;
		Acc.bHasExistingRoot = Tree->RootWidget != nullptr;

		FString RootPath;
		const UPanelWidget* RootParent = nullptr;
		const UWidget* Root = Tree->RootWidget;

		if (!ContainerName.IsEmpty())
		{
			TArray<UWidget*> All;
			CollectTreeWidgets(Tree, All);
			Root = nullptr;
			for (UWidget* Candidate : All)
			{
				if (Candidate && Candidate->GetName() == ContainerName)
				{
					Root = Candidate;
					break;
				}
			}
			if (!Root)
			{
				OutError = FString::Printf(TEXT("找不到容器控件「%s」"), *ContainerName);
				return false;
			}
		}

		if (!Root)
		{
			RootPath = Spec.Name.IsEmpty() ? TEXT("(new root)") : Spec.Name;
			Acc.Added.Add(RootPath);
			for (const TSharedPtr<FNodeSpec>& Child : Spec.Children)
			{
				if (Child.IsValid())
				{
					const FString ChildPath = JoinPath(RootPath, Child->Name);
					Acc.Added.Add(ChildPath);
					DiffNode(nullptr, *Child, ChildPath, Acc);
				}
			}
		}
		else
		{
			RootPath = Root->GetName();
			if (!Spec.Name.IsEmpty() && Spec.Name != RootPath)
			{
				OutWarnings.Add(FString::Printf(
					TEXT("tree 根节点名「%s」与现有根「%s」不同：根控件名不可通过本工具修改，将沿用现有名"),
					*Spec.Name, *RootPath));
			}
			if (Spec.WidgetClass && !Root->IsA(Spec.WidgetClass))
			{
				Acc.ClassMismatch.Add(FString::Printf(TEXT("%s: 现有 %s，要求 %s"),
					*RootPath, *Root->GetClass()->GetName(), *Spec.WidgetClass->GetName()));
			}
			if (Spec.PropsSpec.IsValid() || Spec.SlotSpec.IsValid())
			{
				Acc.Updated.Add(RootPath);
			}
			RootParent = Cast<UPanelWidget>(Root);
			if (RootParent)
			{
				for (const TSharedPtr<FNodeSpec>& Child : Spec.Children)
				{
					if (Child.IsValid())
					{
						DiffNode(RootParent, *Child, JoinPath(RootPath, Child->Name), Acc);
					}
				}
			}
			else if (Spec.Children.Num() > 0)
			{
				OutError = FString::Printf(TEXT("现有根 %s（%s）不是容器控件，不能挂子控件"),
					*Root->GetName(), *Root->GetClass()->GetName());
				return false;
			}

			if (bPrune)
			{
				TSet<FString> Wanted;
				for (const TSharedPtr<FNodeSpec>& Child : Spec.Children)
				{
					if (Child.IsValid())
					{
						Wanted.Add(Child->Name);
					}
				}
				for (const UWidget* Child : GetChildren(RootParent))
				{
					if (Child && !Wanted.Contains(Child->GetName()))
					{
						Acc.Removed.Add(JoinPath(RootPath, Child->GetName()));
					}
				}
			}
		}

		OutDiff = MakeShared<FJsonObject>();
		auto ToArray = [](const TArray<FString>& Items)
		{
			TArray<TSharedPtr<FJsonValue>> Array;
			Array.Reserve(Items.Num());
			for (const FString& Item : Items)
			{
				Array.Add(MakeShared<FJsonValueString>(Item));
			}
			return Array;
		};
		OutDiff->SetArrayField(TEXT("added"), ToArray(Acc.Added));
		OutDiff->SetArrayField(TEXT("updated"), ToArray(Acc.Updated));
		OutDiff->SetArrayField(TEXT("removed"), ToArray(Acc.Removed));
		OutDiff->SetArrayField(TEXT("classMismatch"), ToArray(Acc.ClassMismatch));
		OutDiff->SetBoolField(TEXT("hasExistingRoot"), Acc.bHasExistingRoot);
		return true;
	}

	// ── 实写 ────────────────────────────────────────────────────────

	namespace
	{
		struct FApplyContext
		{
			UWidgetBlueprint* Blueprint = nullptr;
			UWidgetTree* Tree = nullptr;
			bool bPrune = false;
			TArray<FString> Warnings;
			FString Error;
			/** 结构先全部建好，再统一写属性/槽位：重排会重建 Slot，先写会被覆盖 */
			TArray<TPair<UWidget*, const FNodeSpec*>> Writes;
			TArray<TPair<UPanelWidget*, TArray<UWidget*>>> Orders;
		};

		/** 重排子控件。RemoveChild 会销毁槽位对象，所以先快照槽位、重排后回灌。 */
		bool ReorderChildren(FApplyContext& Ctx, UPanelWidget* Panel, const TArray<UWidget*>& Desired)
		{
			if (!Panel)
			{
				return true;
			}

			// 目标顺序 = spec 顺序在前，未被提及的既有子控件按原序接在后面。
			// 不能只用 Desired：RemoveChild 会摘掉所有子控件，若只把 spec 里的挂回去，
			// 其余子控件会变成"有树无父"的孤儿（属性还在，但不再参与布局，且不易察觉）。
			TArray<UWidget*> Final = Desired;
			for (UWidget* Child : GetChildren(Panel))
			{
				if (Child && !Final.Contains(Child))
				{
					Final.Add(Child);
				}
			}

			const TArray<UWidget*> Current = GetChildren(Panel);
			bool bSame = Current.Num() == Final.Num();
			if (bSame)
			{
				for (int32 Index = 0; Index < Current.Num(); ++Index)
				{
					if (Current[Index] != Final[Index])
					{
						bSame = false;
						break;
					}
				}
			}
			if (bSame)
			{
				return true;
			}

			TMap<UWidget*, TSharedPtr<FJsonObject>> Snapshots;
			for (UWidget* Child : Current)
			{
				if (Child)
				{
					Snapshots.Add(Child, AgentWidgetSchema::ExportSlotJson(Child->Slot));
				}
			}

			for (int32 Index = Current.Num() - 1; Index >= 0; --Index)
			{
				Panel->RemoveChild(Current[Index]);
			}

			for (UWidget* Child : Final)
			{
				if (!Child)
				{
					continue;
				}
				UPanelSlot* NewSlot = Panel->AddChild(Child);
				if (!NewSlot)
				{
					Ctx.Warnings.Add(FString::Printf(TEXT("重排时 %s 重新挂载到 %s 失败"),
						*Child->GetName(), *Panel->GetName()));
					continue;
				}
				if (const TSharedPtr<FJsonObject>* Snapshot = Snapshots.Find(Child))
				{
					if (Snapshot && (*Snapshot).IsValid() && (*Snapshot)->Values.Num() > 0)
					{
						FString SlotError;
						AgentWidgetSchema::ApplySlotJson(NewSlot, *Snapshot, SlotError);
					}
				}
			}
			return true;
		}

		UWidget* EnsureNode(FApplyContext& Ctx, UPanelWidget* Parent, const FNodeSpec& Spec, const FString& Path)
		{
			if (!Ctx.Error.IsEmpty())
			{
				return nullptr;
			}
			if (Spec.Name.IsEmpty())
			{
				Ctx.Error = FString::Printf(
					TEXT("%s: 子控件必须给 name —— 没有名字就无法按名匹配，重跑会重复创建"), *Path);
				return nullptr;
			}

			UWidget* Widget = FindChildByName(Parent, Spec.Name);
			if (Widget)
			{
				if (Spec.WidgetClass && !Widget->IsA(Spec.WidgetClass))
				{
					Ctx.Error = FString::Printf(
						TEXT("%s: 现有控件是 %s，要求 %s。要重建该节点：先用 prune 删掉它，或用 mode=replace 整树重建"),
						*Path, *Widget->GetClass()->GetName(), *Spec.WidgetClass->GetName());
					return nullptr;
				}
			}
			else
			{
				if (!Spec.WidgetClass)
				{
					Ctx.Error = FString::Printf(
						TEXT("%s: 控件不存在且未给 class，无法创建（只改属性的节点也应写明 class 以便校验）"), *Path);
					return nullptr;
				}

				// 名字必须全局唯一：重名会让 BindWidget 绑到错误控件，且 UMG 编译器不一定报错
				TArray<UWidget*> All;
				CollectTreeWidgets(Ctx.Tree, All);
				for (const UWidget* Existing : All)
				{
					if (Existing && Existing->GetName() == Spec.Name)
					{
						Ctx.Error = FString::Printf(
							TEXT("%s: 名字「%s」已被另一个节点占用（同名控件无法区分，且会破坏 BindWidget 绑定）"),
							*Path, *Spec.Name);
						return nullptr;
					}
				}

				Widget = Ctx.Tree->ConstructWidget<UWidget>(Spec.WidgetClass, FName(*Spec.Name));
				if (!Widget)
				{
					Ctx.Error = FString::Printf(TEXT("%s: 构造 %s 失败"), *Path, *Spec.WidgetClass->GetName());
					return nullptr;
				}
				if (!Parent->AddChild(Widget))
				{
					Ctx.Error = FString::Printf(TEXT("%s: 父容器 %s 拒绝添加子控件（可能已达最大子控件数）"),
						*Path, *Parent->GetName());
					return nullptr;
				}
				RegisterWidgetGuid(Ctx.Blueprint, Widget);
			}

			if (Spec.Children.Num() > 0)
			{
				UPanelWidget* AsPanel = Cast<UPanelWidget>(Widget);
				if (!AsPanel)
				{
					Ctx.Error = FString::Printf(TEXT("%s: %s 不是容器控件，不能有子控件"),
						*Path, *Widget->GetClass()->GetName());
					return nullptr;
				}

				TArray<UWidget*> DesiredChildren;
				for (const TSharedPtr<FNodeSpec>& ChildSpec : Spec.Children)
				{
					if (!ChildSpec.IsValid())
					{
						continue;
					}
					const FString ChildPath = JoinPath(Path, ChildSpec->Name);
					if (UWidget* Child = EnsureNode(Ctx, AsPanel, *ChildSpec, ChildPath))
					{
						DesiredChildren.Add(Child);
					}
					if (!Ctx.Error.IsEmpty())
					{
						return nullptr;
					}
				}

				if (Ctx.bPrune)
				{
					TSet<UWidget*> Keep;
					for (UWidget* Kept : DesiredChildren)
					{
						Keep.Add(Kept);
					}
					for (UWidget* Existing : GetChildren(AsPanel))
					{
						if (Existing && !Keep.Contains(Existing))
						{
							UnregisterWidgetGuid(Ctx.Blueprint, Existing->GetFName());
							AsPanel->RemoveChild(Existing);
							Ctx.Tree->RemoveWidget(Existing);
							Ctx.Warnings.Add(FString::Printf(TEXT("prune: 已删除 %s/%s"), *Path, *Existing->GetName()));
						}
					}
				}

				Ctx.Orders.Emplace(AsPanel, MoveTemp(DesiredChildren));
			}

			Ctx.Writes.Emplace(Widget, &Spec);
			return Widget;
		}
	}

	bool ApplyTree(UWidgetBlueprint* Blueprint, const FNodeSpec& Spec, bool bPrune, bool bReplace,
	               TArray<FString>& OutWarnings, FString& OutError, const FString& ContainerName)
	{
		if (!Blueprint || !Blueprint->WidgetTree)
		{
			OutError = TEXT("WidgetTree 为空");
			return false;
		}

		UWidgetTree* Tree = Blueprint->WidgetTree;
		Tree->Modify();
		Blueprint->Modify();

		// 容器模式下不动整棵树，bReplace 无意义，显式拒绝而不是静默忽略
		if (bReplace && !ContainerName.IsEmpty())
		{
			OutError = TEXT("mode=replace 只能用于整树（不能与 container 同时使用）");
			return false;
		}

		if (bReplace && Tree->RootWidget)
		{
			TArray<UWidget*> Old;
			CollectTreeWidgets(Tree, Old);
			Tree->RootWidget = nullptr;
			for (UWidget* Widget : Old)
			{
				if (Widget)
				{
					UnregisterWidgetGuid(Blueprint, Widget->GetFName());
					Widget->Rename(nullptr, GetTransientPackage(), REN_DontCreateRedirectors);
				}
			}
		}

		FApplyContext Ctx;
		Ctx.Blueprint = Blueprint;
		Ctx.Tree = Tree;
		Ctx.bPrune = bPrune;

		UWidget* Root = Tree->RootWidget;
		UPanelWidget* RootPanel = Cast<UPanelWidget>(Root);

		if (!ContainerName.IsEmpty())
		{
			TArray<UWidget*> All;
			CollectTreeWidgets(Tree, All);
			Root = nullptr;
			for (UWidget* Candidate : All)
			{
				if (Candidate && Candidate->GetName() == ContainerName)
				{
					Root = Candidate;
					break;
				}
			}
			if (!Root)
			{
				OutError = FString::Printf(TEXT("找不到容器控件「%s」"), *ContainerName);
				return false;
			}
			RootPanel = Cast<UPanelWidget>(Root);
			if (!RootPanel)
			{
				OutError = FString::Printf(TEXT("「%s」是 %s，不是容器控件，不能挂子控件"),
					*ContainerName, *Root->GetClass()->GetName());
				return false;
			}
		}
		else if (!Root)
		{
			if (!Spec.WidgetClass)
			{
				OutError = TEXT("树为空，tree 根节点必须给 class（例如 CanvasPanel）");
				return false;
			}
			Root = Tree->ConstructWidget<UWidget>(Spec.WidgetClass, Spec.Name.IsEmpty() ? NAME_None : FName(*Spec.Name));
			if (!Root)
			{
				OutError = FString::Printf(TEXT("创建根控件失败（%s）"), *Spec.WidgetClass->GetName());
				return false;
			}
			Tree->RootWidget = Root;
			RootPanel = Cast<UPanelWidget>(Root);
			RegisterWidgetGuid(Blueprint, Root);
		}
		else
		{
			if (Spec.WidgetClass && !Root->IsA(Spec.WidgetClass))
			{
				OutError = FString::Printf(
					TEXT("现有根 %s 是 %s，tree 要求 %s。要整树重建请传 mode=replace"),
					*Root->GetName(), *Root->GetClass()->GetName(), *Spec.WidgetClass->GetName());
				return false;
			}
			if (!Spec.Name.IsEmpty() && Spec.Name != Root->GetName())
			{
				Ctx.Warnings.Add(FString::Printf(
					TEXT("tree 根节点名「%s」与现有根「%s」不同：根控件名不可改，沿用现有名"),
					*Spec.Name, *Root->GetName()));
			}
		}

		Ctx.Writes.Emplace(Root, &Spec);

		if (Spec.Children.Num() > 0)
		{
			if (!RootPanel)
			{
				OutError = FString::Printf(TEXT("根控件 %s（%s）不是容器，不能挂子控件"),
					*Root->GetName(), *Root->GetClass()->GetName());
				return false;
			}

			TArray<UWidget*> DesiredChildren;
			for (const TSharedPtr<FNodeSpec>& ChildSpec : Spec.Children)
			{
				if (!ChildSpec.IsValid())
				{
					continue;
				}
				const FString ChildPath = JoinPath(Root->GetName(), ChildSpec->Name);
				if (UWidget* Child = EnsureNode(Ctx, RootPanel, *ChildSpec, ChildPath))
				{
					DesiredChildren.Add(Child);
				}
				if (!Ctx.Error.IsEmpty())
				{
					OutError = Ctx.Error;
					OutWarnings.Append(Ctx.Warnings);
					return false;
				}
			}

			if (bPrune)
			{
				TSet<UWidget*> Keep;
				for (UWidget* Kept : DesiredChildren)
				{
					Keep.Add(Kept);
				}
				for (UWidget* Existing : GetChildren(RootPanel))
				{
					if (Existing && !Keep.Contains(Existing))
					{
						UnregisterWidgetGuid(Blueprint, Existing->GetFName());
						RootPanel->RemoveChild(Existing);
						Tree->RemoveWidget(Existing);
						Ctx.Warnings.Add(FString::Printf(TEXT("prune: 已删除 %s"), *Existing->GetName()));
					}
				}
			}

			Ctx.Orders.Emplace(RootPanel, MoveTemp(DesiredChildren));
		}

		if (!Ctx.Error.IsEmpty())
		{
			OutError = Ctx.Error;
			OutWarnings.Append(Ctx.Warnings);
			return false;
		}

		// 先重排（会重建槽位），再写属性与槽位
		for (const TPair<UPanelWidget*, TArray<UWidget*>>& Order : Ctx.Orders)
		{
			ReorderChildren(Ctx, Order.Key, Order.Value);
		}

		for (const TPair<UWidget*, const FNodeSpec*>& Write : Ctx.Writes)
		{
			UWidget* Widget = Write.Key;
			const FNodeSpec* NodeSpec = Write.Value;
			if (!Widget || !NodeSpec)
			{
				continue;
			}

			FString FieldError;
			if (NodeSpec->PropsSpec.IsValid() &&
				!AgentWidgetSchema::ApplyPropsJson(Widget, NodeSpec->PropsSpec, FieldError, &Ctx.Warnings))
			{
				OutError = FieldError;
				OutWarnings.Append(Ctx.Warnings);
				return false;
			}
			if (NodeSpec->SlotSpec.IsValid() && NodeSpec->SlotSpec->Values.Num() > 0)
			{
				if (!Widget->Slot)
				{
					OutError = FString::Printf(
						TEXT("%s 没有槽位（根控件或未挂载控件不能写 slot），去掉它的 slot 或把它放进子节点"),
						*Widget->GetName());
					OutWarnings.Append(Ctx.Warnings);
					return false;
				}
				if (!AgentWidgetSchema::ApplySlotJson(Widget->Slot, NodeSpec->SlotSpec, FieldError))
				{
					OutError = FString::Printf(TEXT("%s.slot: %s"), *Widget->GetName(), *FieldError);
					OutWarnings.Append(Ctx.Warnings);
					return false;
				}
			}
		}

		OutWarnings.Append(Ctx.Warnings);
		return true;
	}

	// ── 单节点写入 ──────────────────────────────────────────────────

	bool ApplyNodeAt(UWidgetBlueprint* Blueprint, const FString& WidgetName,
	                 const TSharedPtr<FJsonObject>& PropsSpec, const TSharedPtr<FJsonObject>& SlotSpec,
	                 TArray<FString>& OutWarnings, FString& OutError)
	{
		if (!Blueprint || !Blueprint->WidgetTree)
		{
			OutError = TEXT("WidgetTree 为空");
			return false;
		}
		if (WidgetName.IsEmpty())
		{
			OutError = TEXT("缺少 widget（控件名，用 export_widget_tree 可查）");
			return false;
		}

		TArray<UWidget*> All;
		CollectTreeWidgets(Blueprint->WidgetTree, All);
		UWidget* Target = nullptr;
		for (UWidget* Candidate : All)
		{
			if (Candidate && Candidate->GetName() == WidgetName)
			{
				Target = Candidate;
				break;
			}
		}
		if (!Target)
		{
			TArray<FString> Names;
			Names.Reserve(All.Num());
			for (const UWidget* Candidate : All)
			{
				if (Candidate)
				{
					Names.Add(Candidate->GetName());
				}
			}
			OutError = FString::Printf(TEXT("找不到控件「%s」。现有控件：%s"),
				*WidgetName, *FString::Join(Names, TEXT(", ")));
			return false;
		}

		Blueprint->WidgetTree->Modify();
		Blueprint->Modify();

		FString FieldError;
		if (PropsSpec.IsValid() && PropsSpec->Values.Num() > 0 &&
			!AgentWidgetSchema::ApplyPropsJson(Target, PropsSpec, FieldError, &OutWarnings))
		{
			OutError = FieldError;
			return false;
		}
		if (SlotSpec.IsValid() && SlotSpec->Values.Num() > 0)
		{
			if (!Target->Slot)
			{
				OutError = FString::Printf(TEXT("「%s」没有槽位（根控件不能设 slot 布局）"), *WidgetName);
				return false;
			}
			if (!AgentWidgetSchema::ApplySlotJson(Target->Slot, SlotSpec, FieldError))
			{
				OutError = FString::Printf(TEXT("%s.slot: %s"), *WidgetName, *FieldError);
				return false;
			}
		}
		return true;
	}

	// ── BindWidget 契约 ─────────────────────────────────────────────

	bool ValidateBindings(const UWidgetBlueprint* Blueprint, TSharedPtr<FJsonObject>& OutBindings,
	                      TArray<FString>& OutWarnings, FString& OutError)
	{
		if (!Blueprint || !Blueprint->WidgetTree)
		{
			OutError = TEXT("WidgetTree 为空");
			return false;
		}

		const UClass* NativeClass = Blueprint->ParentClass;
		if (!NativeClass)
		{
			OutError = TEXT("蓝图没有父类");
			return false;
		}

		TMap<FString, UWidget*> ByName;
		TArray<UWidget*> All;
		CollectTreeWidgets(Blueprint->WidgetTree, All);
		for (UWidget* Widget : All)
		{
			if (Widget)
			{
				ByName.Add(Widget->GetName(), Widget);
			}
		}

		TArray<TSharedPtr<FJsonValue>> BindingList;
		TArray<FString> MissingRequired;
		TArray<FString> TypeMismatch;

		for (TFieldIterator<FObjectPropertyBase> It(NativeClass, EFieldIteratorFlags::IncludeSuper); It; ++It)
		{
			FObjectPropertyBase* Prop = *It;
			if (!Prop)
			{
				continue;
			}
			const bool bRequired = Prop->HasMetaData(TEXT("BindWidget"));
			const bool bOptional = Prop->HasMetaData(TEXT("BindWidgetOptional"));
			if (!bRequired && !bOptional)
			{
				continue;
			}

			const FString PropertyName = Prop->GetName();
			UWidget* const* Found = ByName.Find(PropertyName);

			TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
			Entry->SetStringField(TEXT("property"), PropertyName);
			Entry->SetStringField(TEXT("type"), Prop->GetCPPType());
			Entry->SetBoolField(TEXT("optional"), bOptional);
			Entry->SetStringField(TEXT("widget"), Found && *Found ? (*Found)->GetName() : FString());
			Entry->SetBoolField(TEXT("ok"), false);

			if (!Found || !*Found)
			{
				if (bRequired)
				{
					MissingRequired.Add(FString::Printf(TEXT("%s（%s）"), *PropertyName, *Prop->GetCPPType()));
				}
				else
				{
					OutWarnings.Add(FString::Printf(
						TEXT("可选绑定 %s 未找到同名控件：运行期会是 nullptr，且编辑器不报错"), *PropertyName));
				}
				BindingList.Add(MakeShared<FJsonValueObject>(Entry));
				continue;
			}

			if (Prop->PropertyClass && !(*Found)->IsA(Prop->PropertyClass))
			{
				TypeMismatch.Add(FString::Printf(TEXT("%s: 控件是 %s，属性要求 %s"),
					*PropertyName, *(*Found)->GetClass()->GetName(), *Prop->PropertyClass->GetName()));
				BindingList.Add(MakeShared<FJsonValueObject>(Entry));
				continue;
			}

			Entry->SetBoolField(TEXT("ok"), true);
			BindingList.Add(MakeShared<FJsonValueObject>(Entry));
		}

		OutBindings = MakeShared<FJsonObject>();
		OutBindings->SetArrayField(TEXT("bindings"), BindingList);
		OutBindings->SetNumberField(TEXT("bindingCount"), BindingList.Num());

		if (MissingRequired.Num() > 0)
		{
			OutError = FString::Printf(
				TEXT("BindWidget 必需属性没有对应控件：%s。请把控件 name 设成属性名（大小写敏感）"),
				*FString::Join(MissingRequired, TEXT("、")));
			return false;
		}
		if (TypeMismatch.Num() > 0)
		{
			OutError = FString::Printf(TEXT("BindWidget 类型不匹配：%s"), *FString::Join(TypeMismatch, TEXT("；")));
			return false;
		}
		return true;
	}

	// ── 编译 ────────────────────────────────────────────────────────

	bool CompileWidgetBlueprint(UWidgetBlueprint* Blueprint, TSharedPtr<FJsonObject>& OutReport, FString& OutError)
	{
		if (!Blueprint)
		{
			OutError = TEXT("蓝图为空");
			return false;
		}

		FCompilerResultsLog Results;
		FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::None, &Results);

		TArray<TSharedPtr<FJsonValue>> Errors;
		TArray<TSharedPtr<FJsonValue>> Warnings;
		TArray<FString> ErrorTexts;
		for (const TSharedRef<FTokenizedMessage>& Message : Results.Messages)
		{
			const FString Text = Message->ToText().ToString();
			const EMessageSeverity::Type Severity = Message->GetSeverity();
			if (Severity == EMessageSeverity::Error)
			{
				Errors.Add(MakeShared<FJsonValueString>(Text));
				ErrorTexts.Add(Text);
			}
			else if (Severity == EMessageSeverity::Warning || Severity == EMessageSeverity::PerformanceWarning)
			{
				Warnings.Add(MakeShared<FJsonValueString>(Text));
			}
		}

		OutReport = MakeShared<FJsonObject>();
		OutReport->SetArrayField(TEXT("errors"), Errors);
		OutReport->SetArrayField(TEXT("warnings"), Warnings);
		OutReport->SetNumberField(TEXT("errorCount"), Results.NumErrors);
		OutReport->SetNumberField(TEXT("warningCount"), Results.NumWarnings);
		OutReport->SetStringField(TEXT("status"), Blueprint->Status == BS_Error ? TEXT("Error") : TEXT("UpToDate"));
		OutReport->SetStringField(TEXT("generatedClass"),
			Blueprint->GeneratedClass ? Blueprint->GeneratedClass->GetPathName() : FString());

		if (Blueprint->Status == BS_Error)
		{
			OutError = ErrorTexts.Num() > 0
				? FString::Join(ErrorTexts, TEXT(" | "))
				: TEXT("编译失败（无错误明细）");
			return false;
		}
		return true;
	}
}
