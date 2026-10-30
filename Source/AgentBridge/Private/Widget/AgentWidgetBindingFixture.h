#pragma once

#include "CoreMinimal.h"
#include "Blueprint/UserWidget.h"
#include "AgentWidgetBindingFixture.generated.h"

class UTextBlock;

/**
 * 仅用于验证写侧工具的 BindWidget 契约门禁，不参与任何运行时逻辑。
 *
 * 为什么放在插件里而不是工程模块：它会成为 WBP 的父类，若挂在 LyraGame 里会被打包含进游戏。
 * 放在 Editor 类型模块的 Private 下，只会在编辑器/命令里存在，且不出现在模块公开头文件里。
 *
 * 两个属性覆盖两档判定：
 *   Title        —— BindWidget（必需）：找不到同名控件必须硬失败
 *   OptionalHint —— BindWidgetOptional：找不到只给 warning（运行期 nullptr，编辑器不报错）
 */
UCLASS()
class UAgentWidgetBindingFixture : public UUserWidget
{
	GENERATED_BODY()

public:
	UPROPERTY(meta = (BindWidget))
	TObjectPtr<UTextBlock> Title;

	UPROPERTY(meta = (BindWidgetOptional))
	TObjectPtr<UTextBlock> OptionalHint;
};
