#include "Asset/AssetExportFilter.h"

#include "Engine/DataTable.h"
#include "UObject/UnrealType.h"

// ============================================================================
// AssetExportFilter —— 导出过滤（类/结构级全量 + 字段级 property path）
// 只在**实际导出时**执行：调用方只传选项，不缓存/传递白名单本身。
// FAssetDataTableCodec 与 FAssetObjectCodec 平级依赖本模块。
// ============================================================================

namespace AssetExportFilter
{
	static const FName MetaKey_ExportToBackend(TEXT("ExportToBackend"));

	// 判定 flag meta 用 HasMetaData（存在即 true），不能用 GetBoolMetaData：
	// UHT 把无值 meta=(ExportToBackend) 存为**空串**（见 .gen.cpp: {"ExportToBackend",""}），
	// 而 FField::GetBoolMetaData 只认 == "true"（Field.h），空串判 false → 无值 meta 全失效。
	bool HasClassLevelExportMeta(const UStruct* SchemaStruct)
	{
		return SchemaStruct && SchemaStruct->HasMetaData(MetaKey_ExportToBackend);
	}

	static void CollectExportPathsRecursive(const UStruct* SchemaStruct, const FString& Prefix, TSet<FString>& OutPaths)
	{
		for (TFieldIterator<FProperty> PropIt(SchemaStruct, EFieldIterationFlags::IncludeSuper); PropIt; ++PropIt)
		{
			const FProperty* Property = *PropIt;
			if (!Property || Property->HasAnyPropertyFlags(CPF_Transient | CPF_Deprecated | CPF_SkipSerialization))
			{
				continue;
			}

			const FString FullPath = Prefix.IsEmpty() ? Property->GetName() : Prefix + TEXT(".") + Property->GetName();
			if (Property->HasMetaData(MetaKey_ExportToBackend))
			{
				OutPaths.Add(FullPath);	// 自带 meta：整字段（含子树）保留
				// 但**不**在这里 continue：meta 标在 struct 上时若内部还有更细粒度的 meta 字段，
				// 应以更细的 path 为准（否则同 struct 内未标 meta 的兄弟字段会跟着漏给后端）。
				// 内部没有任何 meta 字段时本 path 是唯一一条，裁剪时整子树保留。
			}

			// 未标 meta 的嵌套 struct：深入收集内部字段 path（path 唯一性消除同名歧义）
			if (const FStructProperty* StructProperty = CastField<FStructProperty>(Property))
			{
				CollectExportPathsRecursive(StructProperty->Struct, FullPath, OutPaths);
			}
		}
	}

	void CollectExportPaths(const UStruct* SchemaStruct, TSet<FString>& OutPaths)
	{
		OutPaths.Reset();
		if (SchemaStruct)
		{
			CollectExportPathsRecursive(SchemaStruct, FString(), OutPaths);
		}
	}

	/** FullPath 是否为 Paths 中某条 path 的**祖先**（白名单只要求它内部字段，本层要保留下钻机会） */
	static bool IsAncestorOfAnyPath(const TSet<FString>& Paths, const FString& FullPath)
	{
		// 比较串构造一次即可：path 语义下祖先边界必须是点号，避免 Attack 命中 AttackDamage 这类误判
		const FString AncestorPrefix = FullPath + TEXT(".");
		for (const FString& Path : Paths)
		{
			if (Path.StartsWith(AncestorPrefix))
			{
				return true;
			}
		}
		return false;
	}

	void FilterJsonObjectByPaths(const TSet<FString>& Paths, const FString& Prefix, FJsonObject& InOutObject)
	{
		// 两段式：先只读遍历算出裁剪计划，遍历结束后再统一施加。
		// 不写成"持迭代器 Key() 引用 + 原地 RemoveCurrent()"——那种写法依赖 TMap 迭代器
		// 引用语义与容器槽位复用行为（本引擎 TSet/TMap 是稀疏容器实现），既脆弱又难回归。
		TArray<FString> KeysToRemove;
		TArray<TPair<FString, TSharedPtr<FJsonObject>>> ChildrenToRecurse; // FullPath → 子 object

		for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : InOutObject.Values)
		{
			const FString FullPath = Prefix.IsEmpty() ? Pair.Key : Prefix + TEXT(".") + Pair.Key;

			// **祖先优先**：本字段是某条白名单 path 的祖先时要下钻裁剪，而不是"命中即整棵保留"。
			// 顺序不能反：白名单同时含 Nested 与 Nested.Damage 时（meta 标在 struct 上、又标了部分
			// 子字段），先判 Contains 会把未标 meta 的兄弟字段一起放行。
			// 只有真正的 JSON object 才值得下钻。
			// 注意不能靠 AsObject() 判类型：类型不符时它回退到**有效**的空对象，
			// 会让"白名单只要求子字段、而该字段根本不是 object"的脏数据被错误保留。
			if (Pair.Value.IsValid() && Pair.Value->Type == EJson::Object && IsAncestorOfAnyPath(Paths, FullPath))
			{
				ChildrenToRecurse.Emplace(FullPath, Pair.Value->AsObject());
				continue;
			}

			if (Paths.Contains(FullPath))
			{
				continue;	// 命中：整值（含子树）保留
			}

			KeysToRemove.Add(Pair.Key);	// 不在白名单且无后代命中（或类型无法下钻）：删除
		}

		for (const FString& Key : KeysToRemove)
		{
			InOutObject.RemoveField(Key);
		}
		for (const TPair<FString, TSharedPtr<FJsonObject>>& Child : ChildrenToRecurse)
		{
			if (Child.Value.IsValid())
			{
				FilterJsonObjectByPaths(Paths, Child.Key, *Child.Value);	// 祖先：深入裁剪子级
			}
		}
	}

	EExportScope ResolveExportScope(const UStruct* SchemaStruct, bool bFilterByMeta, TSet<FString>& OutPaths)
	{
		OutPaths.Reset();
		if (!bFilterByMeta)
		{
			return EExportScope::Full;	// 关闭过滤 → 全量导出
		}
		if (!SchemaStruct)
		{
			return EExportScope::Skip;	// 过滤开启但拿不到 schema → 不导出
		}
		if (HasClassLevelExportMeta(SchemaStruct))
		{
			return EExportScope::Full;	// 类/结构级 meta → 全部字段导出，不做字段过滤
		}

		CollectExportPaths(SchemaStruct, OutPaths);
		return OutPaths.IsEmpty() ? EExportScope::Skip : EExportScope::Whitelist;
	}

	void CollectFieldComments(const UStruct* SchemaStruct, TArray<TSharedPtr<FJsonValue>>& OutFields)
	{
		OutFields.Reset();
		if (!SchemaStruct)
		{
			return;
		}

		for (TFieldIterator<FProperty> PropIt(SchemaStruct); PropIt; ++PropIt)
		{
			const FProperty* Prop = *PropIt;
			if (!Prop || Prop->HasAnyPropertyFlags(CPF_Transient | CPF_Deprecated | CPF_SkipSerialization))
			{
				continue;
			}

			TSharedRef<FJsonObject> FieldObj = MakeShared<FJsonObject>();
			FieldObj->SetStringField(TEXT("Name"), Prop->GetName());
			FieldObj->SetStringField(TEXT("Type"), Prop->GetCPPType());
			const FString Comment = Prop->GetMetaData(TEXT("ToolTip"));
			if (!Comment.IsEmpty())
			{
				FieldObj->SetStringField(TEXT("Comment"), Comment);
			}
			OutFields.Add(MakeShared<FJsonValueObject>(FieldObj));
		}
	}

	const UStruct* GetExportSchema(const UObject* Asset)
	{
		if (!Asset)
		{
			return nullptr;
		}
		if (const UDataTable* DT = Cast<UDataTable>(Asset))
		{
			return DT->GetRowStruct();
		}
		return Asset->GetClass();
	}

	bool ShouldExportAsset(const UObject* Asset, bool bFilterByMeta)
	{
		TSet<FString> Paths;
		return ResolveExportScope(GetExportSchema(Asset), bFilterByMeta, Paths) != EExportScope::Skip;
	}
}
