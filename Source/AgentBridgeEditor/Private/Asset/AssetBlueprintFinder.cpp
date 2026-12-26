#include "Asset/AssetBlueprintFinder.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "Blueprint/BlueprintSupport.h"
#include "Misc/PackageName.h"
#include "UObject/Class.h"

/**
 * 「按 C++ 类找派生蓝图」实现。
 *
 * 数据来源全是 AssetRegistry 的资产标签，不加载任何 .uasset：
 *   ParentClassPath       直接父类（native 或另一个蓝图）
 *   NativeParentClassPath 最近一个 native 祖先
 *   GeneratedClassPath    蓝图生成类（离线扫描时可能读不到，故自行推导）
 *
 * 派生判定 = 两张图求闭包：
 *   ① native 图：registry 的 GetDerivedClassNames（native 层级）
 *   ② 蓝图图：ParentClassPath 串起来的蓝图链
 * 因此 BP → C++ 中间子类 → 基类 这条路径也能命中（这是 Rider 后端查不到的一类）。
 */

namespace
{
	/** 标签值（export text，如 Class'/Script/UMG.UserWidget'）→ 顶层资产路径 */
	FTopLevelAssetPath TagValueToPath(const FString& TagValue)
	{
		if (TagValue.IsEmpty() || TagValue.Equals(TEXT("None"), ESearchCase::CaseSensitive))
		{
			return FTopLevelAssetPath();
		}

		const FString ObjectPath = FPackageName::ExportTextPathToObjectPath(TagValue);
		FTopLevelAssetPath Result;
		if (!ObjectPath.IsEmpty() && ObjectPath.StartsWith(TEXT("/")) && Result.TrySetPath(ObjectPath))
		{
			return Result;
		}

		// 短类名（老资产的标签可能是 Class'UserWidget'）：回退到已加载的 native 类里找
		FString ShortName = ObjectPath;
		int32 DotIndex = INDEX_NONE;
		if (ShortName.FindLastChar(TEXT('.'), DotIndex))
		{
			ShortName = ShortName.Mid(DotIndex + 1);
		}
		for (const TCHAR* Prefix : { TEXT(""), TEXT("U"), TEXT("A"), TEXT("F") })
		{
			const FString Candidate = FString(Prefix) + ShortName;
			if (Candidate.IsEmpty())
			{
				continue;
			}
			if (UClass* Found = Cast<UClass>(StaticFindFirstObject(
					UClass::StaticClass(), Candidate, EFindFirstObjectOptions::NativeFirst)))
			{
				return Found->GetClassPathName();
			}
		}

		return FTopLevelAssetPath();
	}

	/** native 类都在 /Script/ 下；蓝图生成类在内容包路径下 */
	bool IsNativeClassPath(const FTopLevelAssetPath& Path)
	{
		return Path.GetPackageName().ToString().StartsWith(TEXT("/Script/"));
	}

	/** 蓝图生成类路径：包路径 + 资产名 + "_C"（引擎约定，不依赖标签，离线也准） */
	FTopLevelAssetPath MakeGeneratedClassPath(const FAssetData& Data)
	{
		const FString PackageName = Data.PackageName.ToString();
		const FString AssetName = Data.AssetName.ToString();
		if (PackageName.IsEmpty() || AssetName.IsEmpty())
		{
			return FTopLevelAssetPath();
		}
		return FTopLevelAssetPath(FName(*PackageName), FName(*(AssetName + TEXT("_C"))));
	}

	/** 一个蓝图资产在查询里的全部信息 */
	struct FBlueprintNode
	{
		FAssetData Data;
		FTopLevelAssetPath GeneratedPath;		// 自己的生成类
		FTopLevelAssetPath ParentPath;			// 直接父类（native 或蓝图）
		FTopLevelAssetPath NativeAncestorPath;	// 最近 native 祖先
		FString ParentPathStr;
		FString NativeAncestorPathStr;
		bool bIsWidget = false;
	};

	/** 结果排序：先按包路径，再按资产名，保证输出稳定 */
	bool LessEntry(const AssetBlueprintFinder::FBlueprintDeriveEntry& A, const AssetBlueprintFinder::FBlueprintDeriveEntry& B)
	{
		if (A.PackagePath != B.PackagePath)
		{
			return A.PackagePath < B.PackagePath;
		}
		return A.AssetName < B.AssetName;
	}
}

namespace AssetBlueprintFinder
{
	bool FindDerivedBlueprints(
		const FBlueprintDeriveQuery& Query,
		TArray<FBlueprintDeriveEntry>& OutEntries,
		FString& OutError)
	{
		OutEntries.Reset();

		if (Query.BaseClassPath.IsNull())
		{
			OutError = TEXT("基类路径为空");
			return false;
		}

		IAssetRegistry& Registry = IAssetRegistry::GetChecked();

		// ── 1. 枚举全部蓝图资产 ───────────────────────────────────────
		// 必须全量枚举：蓝图之间的继承边要靠 ParentClassPath 标签串起来，
		// 只按基类过滤资产（FARFilter.ClassPaths）会把蓝图链上的中间节点全丢掉。
		FARFilter Filter;
		Filter.ClassPaths.Add(FTopLevelAssetPath(TEXT("/Script/Engine"), TEXT("Blueprint")));
		Filter.ClassPaths.Add(FTopLevelAssetPath(TEXT("/Script/UMGEditor"), TEXT("WidgetBlueprint")));
		Filter.bRecursiveClasses = true;
		Filter.bRecursivePaths = true;
		if (!Query.PackagePathFilter.IsEmpty())
		{
			Filter.PackagePaths.Add(FName(*Query.PackagePathFilter));
		}

		TArray<FAssetData> BlueprintAssets;
		Registry.GetAssets(Filter, BlueprintAssets);

		TArray<FBlueprintNode> Nodes;
		Nodes.Reserve(BlueprintAssets.Num());
		TMap<FTopLevelAssetPath, int32> NodeIndexByGeneratedPath;

		for (const FAssetData& Data : BlueprintAssets)
		{
			if (!Data.IsTopLevelAsset())
			{
				continue;	// 跳过 One File Per Actor 的实例
			}

			FBlueprintNode Node;
			Node.Data = Data;
			Node.GeneratedPath = MakeGeneratedClassPath(Data);
			Node.bIsWidget = Data.AssetClassPath == FTopLevelAssetPath(TEXT("/Script/UMGEditor"), TEXT("WidgetBlueprint"));

			const FString ParentTag = Data.GetTagValueRef<FString>(FBlueprintTags::ParentClassPath);
			const FString NativeTag = Data.GetTagValueRef<FString>(FBlueprintTags::NativeParentClassPath);
			Node.ParentPath = TagValueToPath(ParentTag);
			Node.NativeAncestorPath = TagValueToPath(NativeTag);
			Node.ParentPathStr = Node.ParentPath.IsNull() ? FString() : Node.ParentPath.ToString();
			Node.NativeAncestorPathStr = Node.NativeAncestorPath.IsNull() ? FString() : Node.NativeAncestorPath.ToString();

			const int32 Index = Nodes.Add(Node);
			if (!Node.GeneratedPath.IsNull())
			{
				NodeIndexByGeneratedPath.Add(Node.GeneratedPath, Index);
			}
		}

		// ── 2. native 派生闭包 ─────────────────────────────────────────
		// 基类是 native 时才需要；基类是蓝图时走蓝图链即可。
		const bool bBaseIsNative = IsNativeClassPath(Query.BaseClassPath);
		TSet<FTopLevelAssetPath> NativeDerived;
		UClass* BaseClassObject = nullptr;
		if (bBaseIsNative)
		{
			NativeDerived.Add(Query.BaseClassPath);
			TSet<FTopLevelAssetPath> DerivedNames;
			Registry.GetDerivedClassNames({ Query.BaseClassPath }, {}, DerivedNames);
			for (const FTopLevelAssetPath& Derived : DerivedNames)
			{
				if (IsNativeClassPath(Derived))
				{
					NativeDerived.Add(Derived);
				}
			}

			// native 类可能在未加载的模块里，registry 闭包不完整；能拿到 UClass 就再判一次 IsChildOf
			BaseClassObject = Cast<UClass>(StaticFindFirstObject(
				UClass::StaticClass(),
				Query.BaseClassPath.GetAssetName().ToString(),
				EFindFirstObjectOptions::NativeFirst));
		}

		// ── 3. 逐个蓝图判定派生关系 ───────────────────────────────────
		TArray<FBlueprintDeriveEntry> Results;
		Results.Reserve(Nodes.Num());

		for (const FBlueprintNode& Node : Nodes)
		{
			if (Query.bWidgetOnly && !Node.bIsWidget)
			{
				continue;
			}

			// 沿蓝图父链上溯，统计蓝图跳数，并找到派生判定依据
			int32 BlueprintDepth = 0;
			bool bDerived = false;
			bool bDirect = false;
			FTopLevelAssetPath NativeRoot;

			FTopLevelAssetPath Cur = Node.ParentPath;
			TSet<FTopLevelAssetPath> Visited;
			while (!Cur.IsNull() && !Visited.Contains(Cur))
			{
				Visited.Add(Cur);

				if (IsNativeClassPath(Cur))
				{
					NativeRoot = Cur;
					break;
				}

				// 蓝图父类：继续上溯
				if (bBaseIsNative == false && Cur == Query.BaseClassPath)
				{
					bDerived = true;
					bDirect = (BlueprintDepth == 0);
					break;
				}

				const int32* ParentIndex = NodeIndexByGeneratedPath.Find(Cur);
				if (!ParentIndex)
				{
					break;	// 父蓝图不在结果集里（被包路径过滤掉了），到此为止
				}
				Cur = Nodes[*ParentIndex].ParentPath;
				++BlueprintDepth;
			}

			if (!bDerived && bBaseIsNative)
			{
				// native 基类：看最近 native 祖先是否落在基类的派生闭包内
				const FTopLevelAssetPath Ancestor = NativeRoot.IsNull() ? Node.NativeAncestorPath : NativeRoot;
				if (!Ancestor.IsNull())
				{
					if (Query.bRequireExactNativeAncestor)
					{
						bDerived = (Ancestor == Query.BaseClassPath);
					}
					else if (NativeDerived.Contains(Ancestor))
					{
						bDerived = true;
					}
					else if (BaseClassObject)
					{
						// registry 闭包不全时的兜底：直接问 UClass
						if (UClass* AncestorClass = Cast<UClass>(StaticFindFirstObject(
								UClass::StaticClass(),
								Ancestor.GetAssetName().ToString(),
								EFindFirstObjectOptions::NativeFirst)))
						{
							bDerived = AncestorClass->IsChildOf(BaseClassObject);
						}
					}
				}

				bDirect = bDerived && Node.ParentPath == Query.BaseClassPath;
			}

			if (!bDerived)
			{
				continue;
			}

			if (Query.bDirectOnly && !bDirect)
			{
				continue;
			}

			FBlueprintDeriveEntry Entry;
			Entry.ObjectPath = Node.Data.GetObjectPathString();
			Entry.PackagePath = Node.Data.PackagePath.ToString();
			Entry.AssetName = Node.Data.AssetName.ToString();
			Entry.bIsWidget = Node.bIsWidget;
			Entry.ParentClassPath = Node.ParentPathStr;
			Entry.NativeParentClassPath = Node.NativeAncestorPathStr;
			Entry.GeneratedClassPath = Node.GeneratedPath.IsNull() ? FString() : Node.GeneratedPath.ToString();
			Entry.BlueprintDepth = BlueprintDepth;
			Results.Add(MoveTemp(Entry));
		}

		Results.Sort(LessEntry);

		if (Query.Limit > 0 && Results.Num() > Query.Limit)
		{
			Results.SetNum(Query.Limit);
		}

		OutEntries = MoveTemp(Results);
		return true;
	}
}
