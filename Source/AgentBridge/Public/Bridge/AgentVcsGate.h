#pragma once

#include "CoreMinimal.h"

/**
 * 资产版本控制门禁。
 *
 * 为什么需要：agent 直接改表会绕过编辑器的 checkout 提示，最容易出的两类事故是
 *   1) 覆盖别人已签出的资产（本地拿到的是旧内容）；
 *   2) 在本地落后于服务器时写入，等于用旧数据回滚别人的提交。
 *
 * 实现上只用**缓存态**（EStateCacheUsage::Use）：
 *   同步 Execute 会驱动 Slate tick，在渲染回调或 HTTP 线程转发回来的调用栈里重入会崩
 *   （同 GTSourceControlRisk 的结论）。缓存态拿不到时退回文件只读位判断，宁可少报不可崩。
 */
namespace AgentVcs
{
	/** 写操作对 VCS 风险的处置策略 */
	enum class ERiskPolicy : uint8
	{
		/** 记录风险但继续写入 */
		Warn,
		/** 存在风险即拒绝写入 */
		Strict,
	};

	struct FStatus
	{
		bool bSourceControlled = false;
		bool bReadOnly = false;
		bool bCheckedOut = false;
		bool bCheckedOutOther = false;
		FString OtherUser;
		bool bCurrent = true;
		bool bModified = false;

		TArray<FString> Risks;

		bool HasRisk() const { return Risks.Num() > 0; }
	};

	/** 解析策略字符串，无法识别时按 Warn 处理（不因参数拼错而放宽） */
	ERiskPolicy ParsePolicy(const FString& InValue);

	/** 查询单个资产包路径（如 /Game/...）的 VCS 状态 */
	bool Query(const FString& PackageName, FStatus& OutStatus);

	/**
	 * 门禁判定：Strict 且有风险时返回 false 并填充 OutError。
	 * 无论哪种策略，风险都会进 OutLogs，保证 Warn 模式下也留痕。
	 */
	bool Enforce(const FStatus& Status, ERiskPolicy Policy, const FString& PackageName, FString& OutError, TArray<FString>& OutLogs);
}
