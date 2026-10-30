# 写侧工具接口契约设计

_状态：待评审 · 目标引擎 5.7.4 · 宿主：编辑器 HTTP（主）+ commandlet（待定）_

## 1. 范围

只覆盖**资产创建 + 布局搭建**。图逻辑（事件图、函数体）不在本设计内，由 C++ / Lua 承担。

设计目标是让「建一个 WBP、把布局搭出来、编译通过」这条链路可以完全由 agent 走完，
且不依赖 UE 5.8 的实验性 MCP。

## 2. 已核验的引擎事实

以下结论来自 `X:/UE/engine/UnrealEngine`（5.7.4）源码，实施时不再重复验证：

| 事实 | 位置 | 影响 |
|---|---|---|
| `UWidgetTree::RootWidget` 是 **public 可写** UPROPERTY | `Runtime/UMG/Public/Blueprint/WidgetTree.h` | 不需要 duplicate 已有 WBP 来"借壳"，可直接建根 |
| `UBaseWidgetBlueprint::WidgetTree` 是 **public 可写** `TObjectPtr<UWidgetTree>` | `Editor/UnrealEd/Public/BaseWidgetBlueprint.h:17` | 可自行兜底创建 WidgetTree |
| `UWidgetBlueprintFactory::RootWidgetClass` 是 **private** | `Editor/UMGEditor/Classes/WidgetBlueprintFactory.h:34` | **无法**通过工厂指定根控件类型，必须自己换根 |
| 工厂建资产时会按项目设置 `DefaultRootWidget` 自动建根，并 `OnVariableAdded(根名)` | `WidgetBlueprintFactory.cpp:190-198` | 换根会留下孤儿 BP 变量，必须配套 `RemoveMemberVariable` |
| `UWidgetTree::FindWidget(FName)` 可按名查控件 | `WidgetTree.h:30` | 重名检测 O(1) |
| `UPanelWidget::AddChild` 返回**该面板专属**的 `UPanelSlot` | `PanelWidget.h:59` | 槽位类型不用手搓，派生面板自己覆写 |
| `FKismetEditorUtilities::CompileBlueprint` 接受 `FCompilerResultsLog*` | `KismetEditorUtilities.h:169` | 编译错误可结构化取回，不必解析 log 文本 |
| `BindWidget` 绑定依据是**控件名 == 原生属性名** | `WidgetBlueprintCompiler.cpp` `WidgetToMemberVariableMap` | 名字写错 → 运行期 `nullptr`，见 §6 |

## 3. 工具清单

五个工具，分两层：`apply_widget_tree` 是唯一真正的写入引擎，`add_widget` / `set_widget_property`
是它的单节点薄壳（共用同一套 schema 与校验，不做第二套实现）。

### 3.1 `create_widget_blueprint`

```jsonc
{
  "assetPath":   "/Game/UI/Inventory/WBP_Inventory",  // 长包路径，必填
  "parentClass": "GTInventoryWidget",                  // UUserWidget 派生，必填
  "rootPanel":   "CanvasPanel",                        // 可选，空则沿用项目 DefaultRootWidget
  "onExisting":  "fail",                               // fail | reuse
  "compile":     true,
  "save":        true,
  "vcsPolicy":   "warn",                               // warn | strict
  "dryRun":      true
}
```

返回：

```jsonc
{ "objectPath": "...", "parentClass": "GTInventoryWidget", "rootWidget": "CanvasPanel_0",
  "replacedRoot": false, "removedVariables": [], "compiled": true, "saved": true }
```

要点：

- 工厂只能设 `ParentClass`。`rootPanel` 与项目默认根不一致时，走 §5 的换根流程。
- `parentClass` 必须 `IsChildOf(UUserWidget)` 且非 `CLASS_Abstract`，错误信息要指明"新写的 C++ 类需先完成 UHT 编译并重启编辑器"（与 `create_asset` 现有措辞一致）。
- `onExisting=reuse` 时不重建资产，只返回现有状态，交给 `apply_widget_tree` 改。

### 3.2 `apply_widget_tree`（核心）

```jsonc
{
  "objectPath": "/Game/UI/Inventory/WBP_Inventory",
  "tree": {                       // 省略 name 的节点表示"当前根"
    "name": "Canvas_0",
    "class": "CanvasPanel",
    "slot":  { ... },             // 见 §4
    "props": { ... },             // 见 §4
    "children": [ { "name": "Bg", "class": "Image", "slot": {...}, "props": {...} } ]
  },
  "mode":   "merge",              // merge | replace（replace = 整棵树丢弃重建）
  "prune":  false,                // merge 时是否删除 tree 未提及的现有子控件
  "onClassMismatch": "fail",      // fail | replace
  "compile": true, "save": true, "vcsPolicy": "warn", "dryRun": true
}
```

`dryRun` 返回**差异摘要**，不碰资产内存：

```jsonc
{ "applied": false,
  "diff": { "added": ["Canvas_0/Bg"], "updated": ["Canvas_0/Title"],
            "removed": [], "slotChanged": ["Canvas_0/Title"], "reordered": [] },
  "warnings": ["Canvas_0/Title.slot.zOrder 未指定，沿用现值 0"],
  "vcsRisks": [] }
```

### 3.3 `add_widget`（薄壳）

`{ objectPath, parent, name, class, index?, slot?, props? }` + 通用尾部参数。
`parent` 为空表示替换根。返回 `{ widgetName, slotClass, childIndex, actualSlot }`。

### 3.4 `set_widget_property`（薄壳）

`{ objectPath, widget, props?, slot? }` + 通用尾部参数。只改不增删，用于迭代微调。

### 3.5 `compile_widget_blueprint`

```jsonc
{ "objectPath": "...", "save": true }
```

返回：

```jsonc
{ "status": "UpToDate",            // UpToDate | Error | UpToDateWithWarnings
  "errors":   [ { "message": "A required widget binding 'Btn_Close' is missing" } ],
  "warnings": [],
  "bindings": [ { "property": "Btn_Close", "widget": "Btn_Close", "optional": false, "ok": true } ] }
```

`bindings` 复用 `AgentWidgetTree::CollectBindWidgetProperties` + 反查逻辑，
额外把 `BindWidgetOptional` 的未绑定点出来（编译器不报，运行期静默 `nullptr`）。

## 4. 数据 schema：为什么不能直接回灌导出格式

`export_widget_tree` 的 `props` / `slot` 是**给人读的扁平字符串**：

```
slot.LayoutData = "anchors=(0,0,1,1) offsets=(0,0,0,0) align=(0.5,0.5)"
slot.Padding    = "8,8,8,8"
props.Brush     = "brush=... texture=/Game/... tint=(1,1,1,1)"
```

这是 `FormatStruct`（`AgentWidgetTreeExport.cpp:92-160`）的有损描述，反向解析
`FSlateBrush` / `FSlateFontInfo` / `FAnchorData` 不可靠，且引擎升级即失效。

**决策：写侧定义独立的 typed schema，不复用格式化字符串。**

```jsonc
// CanvasPanelSlot
"slot": { "anchors": [0,0,1,1], "offsets": [0,0,0,0], "alignment": [0.5,0.5],
          "autoSize": false, "zOrder": 0 }
// 或（二选一，互斥："position"/"size" 会被换算成 offsets）
"slot": { "anchors": [0,0,0,0], "position": [16,16], "size": [320,48] }

// OverlaySlot / ScrollBoxSlot
"slot": { "padding": [8,8,8,8], "hAlign": "Fill", "vAlign": "Center" }

// VerticalBoxSlot / HorizontalBoxSlot
"slot": { "padding": 4, "hAlign": "Fill", "size": { "rule": "Fill", "value": 1.0 } }

// GridPanelSlot
"slot": { "row": 0, "column": 1, "rowSpan": 1, "columnSpan": 2, "padding": 4 }

// UniformGridSlot
"slot": { "row": 0, "column": 1, "hAlign": "Fill", "vAlign": "Fill" }
```

`props` 只接受三类可无损表达的值：

| 类型 | 写法 | 例 |
|---|---|---|
| 标量 / 枚举 | 原值 | `"Visibility": "SelfHitTestInvisible"`、`"WidthOverride": 320` |
| 文本 | 字符串 | `"Text": "背包"` |
| 颜色 | `[r,g,b,a]` 或 `"#RRGGBBAA"` | `"ColorAndOpacity": "#FFFFFF"` |
| 资源引用 | 对象路径字符串 | `"Brush": { "texture": "/Game/UI/T_Box" }` |

明确**不支持**的：`FSlateBrush` 的九宫格边距、字体样式集、`FSlateFontInfo` 的复合字段。
这类需要显式子键（如 `Brush.margin`），首版不支持就报错，不静默忽略。

配套改造（小改动、向后兼容）：给 `export_widget_tree` 增 `typed: true` 开关，
输出 `slotTyped` / `propsTyped`，与写侧共用同一个 schema 定义头文件
`Public/Widget/WidgetTreeSchema.h`。这样 `export → 改 JSON → apply` 才闭环。

## 5. 换根流程（易踩）

工厂已按项目默认根建好根控件，并把根名注册成 BP 变量。换根必须成对处理：

1. `OldRoot->Modify()`，`WidgetTree->RemoveWidget(OldRoot)`（或 `RootWidget = NewRoot` 前解引用）
2. `FBlueprintEditorUtils::RemoveMemberVariable(Blueprint, OldRoot->GetFName())`
3. `NewRoot = WidgetTree->ConstructWidget<UWidget>(DesiredClass, NAME_None)`
4. `WidgetTree->RootWidget = NewRoot; WidgetBlueprint->OnVariableAdded(NewRoot->GetFName())`
   （`OnVariableAdded` 在 `UWidgetBlueprint` 上，`WidgetBlueprint.h:259`）
5. 若 `mode=merge` 且旧根有子控件，按名把子控件迁到新根（`UPanelWidget::AddChild` 会自动重挂父指针）

漏掉第 2 步的后果：编译时报"孤儿成员变量"，`create_widget_blueprint` 直接失败。

## 6. BindWidget 契约门禁

这是本设计相对 5.8 原生 UMG Toolset 的核心差异点——它不做，我们做。

写入前（`dryRun` 与实写都执行）：

1. 从 `parentClass` 收集全部 `meta=(BindWidget)` / `BindWidgetOptional` 属性（含父类链）
2. 对每个属性，检查写入后的树里是否存在**同名控件**且类型兼容（`IsChildOf(属性类型)`）
3. 结果分三档：
   - 必需且缺失 → **硬失败**，`OutError` 列出属性名 + 期望类型 + "请把控件 name 设为该属性名"
   - 可选且缺失 → `warnings`
   - 类型不匹配 → **硬失败**（运行期 `Cast` 失败，编译器只报 required 的）
4. 顺带检查树内**重名**（`WidgetTree->FindWidget` 已存在则报错，不自动加后缀——自动改名会破坏 BindWidget 契约）

## 7. 执行顺序（决定故障后果）

```
解析参数 → 解析类/面板类型 → [dryRun? 输出 diff 并返回]
  → FScopedTransaction + 逐对象 Modify()
  → 写入（换根 / add / 重排 / 属性 / 槽位）
  → BindWidget 与重名门禁
  → CompileBlueprint(带 FCompilerResultsLog)
  → 编译失败？→ 返回 error，**不落盘**（内存已改，落盘与否是唯一闸门）
  → VCS Enforce（warn/strict）
  → MarkPackageDirty + SavePackagesNow
```

两个刻意的顺序选择：

- **先编译后存盘**：编译失败时磁盘资产保持原样，agent 可以修正后重试，不需要回滚机制。
- **VCS 门禁放在编译之后**：编译是纯内存操作、无副作用；先编译能避免为一次注定失败的写入去问 VCS。

事务：现有 `import_asset` 等工具**没有**包 `FScopedTransaction`，这是已知缺口。新工具必须包，
并在响应里返回事务是否被撤销（供 `close_editor` 之外的"丢弃内存改动"路径使用）。

## 8. 宿主差异与风险

| 项 | 编辑器宿主 | commandlet 宿主 |
|---|---|---|
| UMGEditor 模块 | 已加载 | 需确认 `-run=AgentBridge` 时 UMGEditor 是否可达 |
| `CompileBlueprint` | 正常 | commandlet 内编译存在已知不稳，需实测 |
| 结论 | **首版只支持** | 返回明确错误："widget authoring requires editor host"，不静默降级 |

这是对现有"双宿主"惯例的一次例外，需要显式记录，不要让调用方以为两个宿主都行。

## 9. 实施顺序

| 阶段 | 内容 | 产出 |
|---|---|---|
| P1 | 抽出 `WidgetTreeSchema` 头 + `ApplySlot/ApplyProps` 反射写 | 无工具，可单测 |
| P2 | `create_widget_blueprint`（含换根） | 能建出可编译的空 WBP |
| P3 | `apply_widget_tree` + `dryRun` diff | 能搭布局 |
| P4 | `compile_widget_blueprint` + BindWidget 门禁 | 闭环 |
| P5 | `add_widget` / `set_widget_property` 薄壳 | 迭代手感 |
| P6 | `export_widget_tree` 增 `typed` 输出 | round-trip |

P1–P4 是可用闭环，估算 500–700 行（含校验与错误信息）；P5 各约 40 行；P6 约 80 行。

## 10. 验收标准

1. 用一个带 2 个 `BindWidget` 属性的 C++ 基类（模拟 `GTInventorySlotWidget`），
   全程不打开 UMG 设计器，建出 WBP 并编译通过，`export_widget_tree` 显示 `bindings` 全部 `ok`
2. 故意把控件名写错 → 工具**在写入前**硬失败，且不动资产
3. 搭一个 `CanvasPanel + SizeBox + Overlay + VerticalBox` 的四层嵌套，锚点/内边距与预期一致
4. `dryRun` 重复调用两次结果一致，且资产 `.uasset` 的 mtime 不变
5. 与 5.8 原生工具参数同构（`create_widget_blueprint` / `add_widget` 命名与语义对齐），
   未来若迁移，只需在 dispatcher 里换转发表
