#include "Bridge/AgentVcsGate.h"

#include "HAL/FileManager.h"
#include "ISourceControlModule.h"
#include "ISourceControlProvider.h"
#include "ISourceControlState.h"
#include "Misc/PackageName.h"

DEFINE_LOG_CATEGORY_STATIC(LogAgentVcs, Log, All);

namespace AgentVcs
{
	ERiskPolicy ParsePolicy(const FString& InValue)
	{
		if (InValue.Equals(TEXT("strict"), ESearchCase::IgnoreCase))
		{
			return ERiskPolicy::Strict;
		}
		return ERiskPolicy::Warn;
	}

	bool Query(const FString& PackageName, FStatus& OutStatus)
	{
		OutStatus = FStatus();
		if (PackageName.IsEmpty())
		{
			return false;
		}

		const FString FilePath = FPackageName::LongPackageNameToFilename(
			PackageName, FPackageName::GetAssetPackageExtension());

		if (FilePath.IsEmpty())
		{
			return false;
		}

		OutStatus.bReadOnly = IFileManager::Get().IsReadOnly(*FilePath);

		ISourceControlModule& SourceControlModule = ISourceControlModule::Get();
		if (SourceControlModule.IsEnabled())
		{
			ISourceControlProvider& Provider = SourceControlModule.GetProvider();
			if (Provider.IsAvailable())
			{
				// 只用缓存态：同步 Execute 会驱动 Slate tick，从 HTTP 线程转发回来的栈里调用有重入风险
				const FSourceControlStatePtr State = Provider.GetState(FilePath, EStateCacheUsage::Use);
				if (State.IsValid())
				{
					OutStatus.bSourceControlled = State->IsSourceControlled();
					OutStatus.bCheckedOut = State->IsCheckedOut();
					OutStatus.bCheckedOutOther = State->IsCheckedOutOther(&OutStatus.OtherUser);
					OutStatus.bCurrent = State->IsCurrent();
					OutStatus.bModified = State->IsModified();
				}
			}
		}

		if (OutStatus.bSourceControlled)
		{
			if (!OutStatus.bCurrent)
			{
				OutStatus.Risks.Add(TEXT("本地不是最新版本，写入会覆盖服务器上的新提交"));
			}
			if (OutStatus.bCheckedOutOther)
			{
				OutStatus.Risks.Add(OutStatus.OtherUser.IsEmpty()
					? FString(TEXT("资产已被他人签出"))
					: FString::Printf(TEXT("资产已被 %s 签出"), *OutStatus.OtherUser));
			}
			if (OutStatus.bReadOnly && !OutStatus.bCheckedOut)
			{
				OutStatus.Risks.Add(TEXT("文件只读（未签出），写入需要先 checkout"));
			}
		}
		else if (OutStatus.bReadOnly)
		{
			// 未被 VCS 管理的只读文件同样写不进去，值得单独提示
			OutStatus.Risks.Add(TEXT("文件只读，写入会失败"));
		}

		return true;
	}

	bool Enforce(const FStatus& Status, ERiskPolicy Policy, const FString& PackageName, FString& OutError, TArray<FString>& OutLogs)
	{
		if (!Status.HasRisk())
		{
			return true;
		}

		for (const FString& Risk : Status.Risks)
		{
			OutLogs.Add(FString::Printf(TEXT("[vcs] %s: %s"), *PackageName, *Risk));
		}

		if (Policy == ERiskPolicy::Strict)
		{
			OutError = FString::Printf(TEXT("版本控制门禁拒绝写入 %s：%s（如确认要写入，传 vcsPolicy=\"warn\"）"),
				*PackageName, *FString::Join(Status.Risks, TEXT("；")));
			return false;
		}

		OutLogs.Add(TEXT("[vcs] 策略为 warn，继续写入"));
		return true;
	}
}
