#pragma once

#include "CoreMinimal.h"

class FJsonObject;
class FJsonValue;
class FProperty;
class UObject;
class UPanelSlot;
class UWidget;

/**
 * 布局写侧的 typed JSON schema。
 *
 * 为什么不能直接复用 export_widget_tree 的输出：
 * 导出侧的 props / slot 是 FormatStruct 产出的**有损描述字符串**
 * （FAnchorData 被拼成 "anchors=(..) offsets=(..) align=(..)"，画刷只留 tint/texture 摘要）。
 * 反向解析既不可靠，也会随引擎改格式而失效。所以写侧另立 typed schema：
 * 数值就是数值，枚举就是枚举名，结构体用显式键。
 *
 * 所有写入都走 UPROPERTY 反射，不 Cast 具体控件类 —— 控件属性集随引擎版本变动，
 * 硬编码成员访问会把"引擎升级"变成"工具编译失败"。
 *
 * 硬规则：**不认识的字段一律报错，不静默忽略**。
 * 静默忽略会让 agent 以为设置成功了，而布局在编辑器里看不出差别，
 * 这类"看起来成功"的失败最难排查。
 */
namespace AgentWidgetSchema
{
	/**
	 * 写入槽位布局。字段集由槽位类型决定，见 DescribeSlotFields。
	 * 值为 null 的键会被跳过（便于 agent 用同一份模板喂不同节点）。
	 */
	bool ApplySlotJson(UPanelSlot* Slot, const TSharedPtr<FJsonObject>& Spec, FString& OutError);

	/**
	 * 写入控件属性（文本/颜色/可见性/尺寸覆盖……）。
	 * 支持的属性类型见 WidgetTreeSchema.cpp 的 SetPropertyFromJson。
	 * 结构体只支持白名单（Vector2D / Margin / LinearColor / SlateColor / SlateBrush），
	 * 其余（字体样式集、九宫格）显式报错而不是写一半。
	 */
	bool ApplyPropsJson(UWidget* Widget, const TSharedPtr<FJsonObject>& Spec, FString& OutError,
	                    TArray<FString>* OutWarnings = nullptr);

	/** 单个属性写入，公开出来便于 set_widget_property 之外的场景复用。 */
	bool SetPropertyFromJson(UObject* Owner, FProperty* Prop, const TSharedPtr<FJsonValue>& Value, FString& OutError);

	/**
	 * 把槽位当前值序列化成 typed JSON。
	 * 用途：子控件重排时 RemoveChild 会销毁并重建 Slot（布局数据随之丢失），
	 * 所以重排前要快照、重排后回灌。
	 */
	TSharedPtr<FJsonObject> ExportSlotJson(const UPanelSlot* Slot);

	/** 该槽位类型支持哪些字段名，用于错误信息里告诉 agent "你能写什么"。 */
	FString DescribeSlotFields(const UPanelSlot* Slot);
}
