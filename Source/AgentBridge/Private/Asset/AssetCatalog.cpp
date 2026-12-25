#include "Asset/AssetCatalog.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "Engine/DataAsset.h"
#include "Engine/DataTable.h"
#include "HAL/FileManager.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/StringBuilder.h"

// ============================================================================
// FAssetCatalogEntryIndex —— 导入文件 → 源资产 匹配
// ============================================================================

FAssetCatalogEntryIndex::FAssetCatalogEntryIndex(const TArray<FAssetCatalogEntry>& InEntries)
{
	RelIndex.Reserve(InEntries.Num());
	NameIndex.Reserve(InEntries.Num());
	for (const FAssetCatalogEntry& Entry : InEntries)
	{
		const FString RelKey = Entry.RelativeDir.IsEmpty()
			? Entry.BaseName
			: Entry.RelativeDir + TEXT("/") + Entry.BaseName;
		RelIndex.Add(RelKey, Entry);
		NameIndex.Add(Entry.BaseName, Entry);
	}
}

const FAssetCatalogEntry* FAssetCatalogEntryIndex::Find(const FString& File, const FString& AbsImportDir) const
{
	const FString RelKey = AssetCatalog::MakeRelativeKey(File, AbsImportDir);
	if (const FAssetCatalogEntry* Entry = RelIndex.Find(RelKey))
	{
		return Entry;	// 精确相对路径优先
	}
	return NameIndex.Find(FPaths::GetBaseFilename(RelKey));	// 回退：旧版平铺导出只有文件名
}

// ============================================================================
// AssetCatalog —— 扫描 / 路径 / 文件 / 匹配
// ============================================================================

namespace AssetCatalog
{
	bool DiskDirToPackagePath(const FString& InDir, FString& OutPackagePath)
	{
		if (InDir.IsEmpty())
		{
			return false;
		}

		const FString Trimmed = InDir.TrimStartAndEnd();

		// 已是 Content 虚拟路径（/Game/...、/Plugin/...、/YourFeature/...）：直接使用。
		// 注意单斜杠开头才是包路径，// 开头是 UNC 磁盘路径，不能误判。
		if (Trimmed.Len() > 1 && Trimmed[0] == TEXT('/') && Trimmed[1] != TEXT('/'))
		{
			OutPackagePath = Trimmed;
			return true;
		}

		// 磁盘路径：查**挂载点**换算成包路径。
		// 不能靠 TryConvertFilenameToLongPackageName 探测（老写法拼 __AgentBridge_Probe__.uasset）：
		// 它找不到挂载点时会把「输入路径去掉扩展名」直接当结果返回，只要结果里没有 . \ : 就算成功，
		// 于是不在任何挂载点下的目录会假成功。TryGetMountPointForPath 只在真命中挂载点时返回 true，
		// 正是这里要的语义（未挂载 → false，调用方据此放弃扫描，而不是去扫一个不存在的包路径）。
		FString AbsDir = FPaths::ConvertRelativePathToFull(Trimmed);
		// 去掉尾分隔符：TryMakeChildPathRelativeTo 只裁剪 Parent 的冗余尾斜杠，Child 带尾斜杠时
		// 相对路径会算成 "/"，包路径就会多出一截空段。
		FPaths::NormalizeDirectoryName(AbsDir);

		TStringBuilder<256> MountPointPackageName;
		TStringBuilder<256> MountPointFilePath;
		TStringBuilder<256> RelPath;
		if (!FPackageName::TryGetMountPointForPath(AbsDir, MountPointPackageName, MountPointFilePath, RelPath))
		{
			return false;	// 不在任何挂载点下（Intermediate/ 等纯输出目录）
		}

		// 挂载点包名 + 相对路径。挂载点 RootPath 自带尾斜杠（引擎注册的是 "/Game/"），
		// 磁盘目录恰好就是挂载点根时相对路径为空 → 直接拼出来会得到 "/Game/"。
		// 包路径不带尾斜杠：下游用它做**目录边界前缀匹配**（AssetPackagePath[len] == '/'），
		// 多一截尾斜杠会让子目录判定整体失效。
		FString MountPoint = MountPointPackageName.ToString();
		while (MountPoint.Len() > 1 && MountPoint.EndsWith(TEXT("/")))
		{
			MountPoint.LeftChopInline(1);
		}

		FString Relative = RelPath.ToString();
		// 相对路径只剩分隔符（同根目录/分隔符差异场景）：同样按"空"处理，避免拼出 "//"
		while (!Relative.IsEmpty() && (Relative[0] == TEXT('/') || Relative[0] == TEXT('\\')))
		{
			Relative.RightChopInline(1);
		}

		OutPackagePath = MountPoint;
		if (!Relative.IsEmpty())
		{
			OutPackagePath += TEXT("/");
			OutPackagePath += Relative;
		}
		return !OutPackagePath.IsEmpty();
	}

	bool NormalizeDirToDiskPath(const FString& InDir, FString& OutDiskDir)
	{
		FString Trimmed = InDir.TrimStartAndEnd();
		if (Trimmed.IsEmpty())
		{
			return false;
		}

		// 单斜杠开头 = 包路径（// 开头是 UNC 磁盘路径）
		if (Trimmed.Len() > 1 && Trimmed[0] == TEXT('/') && Trimmed[1] != TEXT('/'))
		{
			// 去尾斜杠（含重复斜杠）后拼一个探测文件名再取所在目录：
			// LongPackageNameToFilename 把入参当**包文件**换算、不会补分隔符，
			// 若直接对目录包路径取 GetPath 会连带吃掉最后一段（/Game/Data -> Content）。
			while (Trimmed.Len() > 1 && Trimmed.EndsWith(TEXT("/")))
			{
				Trimmed.LeftChopInline(1);
			}

			FString Probe;
			// 用 Try* 版本：未挂载的包路径返回 false，而不是走 Fatal 把编辑器打崩
			if (!FPackageName::TryConvertLongPackageNameToFilename(Trimmed + TEXT("/__AgentBridge_Probe__"), Probe))
			{
				return false;
			}

			OutDiskDir = FPaths::GetPath(Probe);
			return !OutDiskDir.IsEmpty();
		}

		OutDiskDir = Trimmed;
		return true;
	}

	FString GetAssetFileName(const FString& AssetObjectPath)
	{
		if (AssetObjectPath.IsEmpty())
		{
			return FString();
		}
		return FPackageName::LongPackageNameToFilename(FPackageName::ObjectPathToPackageName(AssetObjectPath));
	}

	TArray<FString> ListFilesInDirectory(const FString& Dir, const TCHAR* Ext)
	{
		TArray<FString> Files;
		if (!Dir.IsEmpty() && IFileManager::Get().DirectoryExists(*Dir))
		{
			IFileManager::Get().FindFilesRecursive(Files, *Dir, Ext, true, false);
		}
		return Files;
	}

	bool IsMetaSidecarFile(const FString& InFile)
	{
		return InFile.EndsWith(TEXT(".meta.json"), ESearchCase::IgnoreCase);
	}

	TArray<FString> ListDataFilesInDirectory(const FString& Dir)
	{
		TArray<FString> Files = ListFilesInDirectory(Dir, JsonExt);
		Files.Append(ListFilesInDirectory(Dir, CsvExt));
		// 排除字段注释 sidecar（.meta.json），它不是导入数据
		Files.RemoveAll([](const FString& File) { return IsMetaSidecarFile(File); });
		Files.Sort();
		return Files;
	}

	FString GetExportTargetFile(const FAssetCatalogEntry& Entry, const FString& OutPutDir, const TCHAR* Ext)
	{
		const FString OutDir = Entry.RelativeDir.IsEmpty()
			? OutPutDir
			: FPaths::Combine(OutPutDir, Entry.RelativeDir);
		return FPaths::Combine(OutDir, Entry.BaseName + Ext);
	}

	/** 源资产 .uasset 的磁盘修改时间；无法解析时返回 MinValue */
	static FDateTime GetAssetFileTime(const FString& AssetObjectPath)
	{
		const FString AssetFile = GetAssetFileName(AssetObjectPath);
		if (AssetFile.IsEmpty() || !IFileManager::Get().FileExists(*AssetFile))
		{
			return FDateTime::MinValue();
		}
		return IFileManager::Get().GetTimeStamp(*AssetFile);
	}

	bool IsExportTargetNewer(const FAssetCatalogEntry& Entry, const FString& OutPutDir, const TCHAR* Ext, bool bAssetDirty)
	{
		if (bAssetDirty)
		{
			return false;	// 本地已改过资产：导出的是本地较新内容，不算风险
		}

		const FDateTime AssetTime = GetAssetFileTime(Entry.ObjectPath);
		if (AssetTime == FDateTime::MinValue())
		{
			return false;
		}

		const FDateTime FileTime = IFileManager::Get().GetTimeStamp(*GetExportTargetFile(Entry, OutPutDir, Ext));
		return FileTime > AssetTime;
	}

	FString MakeRelativeKey(const FString& File, const FString& AbsBaseDir)
	{
		// MakePathRelativeTo 内部对第二个参数按"文件路径"处理（取 GetPath 去掉最后一段），
		// 基目录必须以 / 结尾，否则会连带吃掉最后一段（D:/Out/Config 变成 D:/Out，
		// 相对 key 就多出一级目录，精确匹配失效）。注意 NormalizeDirectoryName 恰好会
		// **去掉**尾斜杠，所以规范化之后必须显式补回，不能只调它。
		FString BaseDir = AbsBaseDir;
		FPaths::NormalizeDirectoryName(BaseDir);
		if (!BaseDir.EndsWith(TEXT("/")))
		{
			BaseDir += TEXT("/");
		}

		FString Relative = File;
		FPaths::MakePathRelativeTo(Relative, *BaseDir);
		FPaths::NormalizeFilename(Relative);

		const FString Base = FPaths::GetBaseFilename(Relative);
		const FString Dir = FPaths::GetPath(Relative);
		return Dir.IsEmpty() ? Base : Dir + TEXT("/") + Base;
	}

	void SortEntriesForDisplay(TArray<FAssetCatalogEntry>& InOutEntries)
	{
		// 单次排序：DataAsset 整体置前，同类内按 ObjectPath 字母序。
		// 不写成"排两次"——TArray::Sort 非稳定，第二次排序会打乱第一次的结果顺序。
		InOutEntries.Sort([](const FAssetCatalogEntry& A, const FAssetCatalogEntry& B)
		{
			if (A.Kind != B.Kind)
			{
				return A.Kind == EAssetCatalogKind::DataAsset;
			}
			return A.ObjectPath < B.ObjectPath;
		});
	}

	TArray<FAssetCatalogEntry> ScanAssetEntries(const FString& SourceContentDir)
	{
		TArray<FAssetCatalogEntry> Result;

		FString SourcePackagePath;
		if (!DiskDirToPackagePath(SourceContentDir, SourcePackagePath))
		{
			return Result;
		}
		if (SourcePackagePath.EndsWith(TEXT("/")))
		{
			SourcePackagePath.LeftChopInline(1);
		}

		FAssetRegistryModule& AssetRegistryModule =
			FModuleManager::LoadModuleChecked<FAssetRegistryModule>(AssetRegistryConstants::ModuleName);

		// 分两组查询 DataTable / DataAsset（各查各的，Kind 由命中来源决定）。
		// 不能用单个 Filter 塞两个 ClassPaths 再靠 IsAssetLoaded() 判 Kind：资产未加载时
		// GetAsset() 为 null → 恒被判成 DataTable，DA 会走错分支（Cast<UDataTable> 失败）。
		// bRecursiveClasses 必须开：ClassPaths 默认只匹配精确类，而 DA 几乎都是派生类
		// （UPrimaryDataAsset / 蓝图或 C++ 派生），不开则一个 DA 都扫不到。
		struct FKindQuery
		{
			const UClass* Class;
			EAssetCatalogKind Kind;
		};
		const FKindQuery Queries[] = {
			{ UDataTable::StaticClass(), EAssetCatalogKind::DataTable },
			{ UDataAsset::StaticClass(), EAssetCatalogKind::DataAsset },
		};

		TArray<TPair<FAssetData, EAssetCatalogKind>> Assets;
		for (const FKindQuery& Query : Queries)
		{
			FARFilter Filter;
			Filter.PackagePaths.Add(FName(*SourcePackagePath));
			Filter.ClassPaths.Add(Query.Class->GetClassPathName());
			Filter.bRecursivePaths = true;
			Filter.bRecursiveClasses = true;

			TArray<FAssetData> Batch;
			AssetRegistryModule.Get().GetAssets(Filter, Batch);
			for (const FAssetData& Asset : Batch)
			{
				if (Asset.IsValid())
				{
					Assets.Emplace(Asset, Query.Kind);
				}
			}
		}

		Result.Reserve(Assets.Num());
		for (const TPair<FAssetData, EAssetCatalogKind>& Pair : Assets)
		{
			const FAssetData& Asset = Pair.Key;
			if (!Asset.IsValid())
			{
				continue;
			}

			FAssetCatalogEntry Entry;
			Entry.ObjectPath = Asset.GetObjectPathString();
			Entry.BaseName = FPaths::GetBaseFilename(Entry.ObjectPath);
			Entry.Kind = Pair.Value;
			// 注意：白名单（meta=(ExportToBackend) 字段）不在此收集——收集需加载资产取 schema，
			// 而本函数被 GUI RefreshCache 高频调用，扫描即全量加载会把所有配置表拉进内存。
			// 白名单延后到 BatchExportAll 导出循环内收集（那里反正要 LoadAsset，零额外加载）。

			// 资产包路径相对源包路径的子目录（如 /YourFeature/Data/Shared/Sub/Foo -> Sub）
			const FString AssetPackagePath = FPackageName::ObjectPathToPackageName(Entry.ObjectPath);
			// 注意目录边界：前缀必须恰好是目录边界，避免 /Data/SharedX 被误判为 /Data/Shared 的子路径
			if (AssetPackagePath.Len() > SourcePackagePath.Len()
				&& AssetPackagePath.StartsWith(SourcePackagePath)
				&& AssetPackagePath[SourcePackagePath.Len()] == TEXT('/'))
			{
				FString Relative = AssetPackagePath.RightChop(SourcePackagePath.Len());
				Relative.RightChopInline(1);
				Entry.RelativeDir = FPaths::GetPath(Relative);
			}

			Result.Add(MoveTemp(Entry));
		}

		return Result;
	}
}
