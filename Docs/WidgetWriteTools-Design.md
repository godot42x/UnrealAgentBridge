# 写侧工具接口契约设计

_状态：**已实施（P1–P5）并完成离线端到端验证** · 目标引擎 5.7.4 · 宿主：编辑器 HTTP + commandlet（两者均实测可用）_

> 实施后订正了三处原设计判断，正文已就地改写，并在 §11 记录订正原因。
> 不要按旧结论行事：**不需要 UWidgetBlueprintFactory，也不需要换根流程**。

## 1. 范围

只覆盖**资产创建 + 布局搭建**。图逻辑（事件图、函数体）不在本设计内，由 C++ / Lua 承担。

设计目标是让「建一个 WBP、把布局搭出来、编译通过」这条链路可以完全由 agent 走完，
且不依赖 UE 5.8 的实验性 MCP。

## 2. 已核验的引擎事实

以下结论来自 `X:/UE/engine/UnrealEngine`（5.7.4）源码，实施时不再重复验证：

| 事实 | 位置 | 影响 |
|---|---|---|
| `UWidgetTree::RootWidget` 是 **public 可写** UPROPERTY | `Runtime/UMG/Public/Blueprint/WidgetTree.h` | 不需要 duplicate 已有 WBP 来"借壳"，可直接建根 |
| `UBaseWidgetBlueprint` 构造函数里 `WidgetTree = CreateDefaultSubobject<UWidgetTree>` | `Editor/UnrealEd/Private/BaseWidgetBlueprint.cpp:13` | 任何 `UWidgetBlueprint` 都自带非空 WidgetTree，无需兜底创建 |
| `FKismetEditorUtilities::CreateBlueprint` 直接产出 `UWidgetBlueprint`（现有 `create_asset` 已这么做） | `AgentToolDispatcher.cpp` 的 Blueprint 分支 | **绕开工厂**，根控件完全由我们决定，不存在"工厂私有 RootWidgetClass"问题 |
| `UWidgetTree::FindWidget(FName)` 可按名查控件，但读的是编辑期缓存 `AllWidgets`，`RemoveWidget` 不同步 | `WidgetTree.h:30` / `WidgetTree.cpp:128` | 会话内查重**不能**用 FindWidget，要走 `GetAllWidgets` 的真实树遍历 |
| `UPanelWidget::AddChild` 返回**该面板专属**的 `UPanelSlot` | `PanelWidget.h:59` | 槽位类型不用手搓，派生面板自己覆写 |
| `FKismetEditorUtilities::CompileBlueprint` 接受 `FCompilerResultsLog*` | `KismetEditorUtilities.h:169` | 编译错误可结构化取回，不必解析 log 文本 |
| `BindWidget` 绑定依据是**控件名 == 原生属性名** | `WidgetBlueprintCompiler.cpp` `WidgetToMemberVariableMap` | 名字写错 → 运行期 `nullptr`，见 §6 |
| 编译期要求每个 source widget 都在 `WidgetVariableNameToGuidMap` 里有 GUID | `WidgetBlueprintCompiler.cpp:794` | 见 §5.1，漏了会持续刷 ensure |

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

## 5. 根控件与「新控件必须登记 GUID」

### 5.1 新控件的 GUID 登记（**实施中发现的必做项**）

`ConstructWidget` + `AddChild` 只建立控件树，**不会**在 `UWidgetBlueprint::WidgetVariableNameToGuidMap`
里登记条目。而 UMG 编译器在"资产已从磁盘加载"的分支里会校验覆盖度：

```cpp
// WidgetBlueprintCompiler.cpp:794
ensureAlwaysMsgf(WidgetBP->WidgetVariableNameToGuidMap.Contains(Widget->GetFName()),
                 TEXT("Widget [%s] was added but did not get a GUID"), *Widget->GetName());
```

它是 **ensure 不是硬失败**：资产照样编译成 `UpToDate`、照样保存、功能看起来完全正常，
只是日志里每个控件刷一条 ensure。这类"表面成功、日志脏"的缺陷如果不看日志根本发现不了。

所以每建一个控件，必须调一次引擎自己的入口：

```cpp
if (!Blueprint->WidgetVariableNameToGuidMap.Contains(Name))
{
    Blueprint->OnVariableAdded(Name);   // 内部 Emplace(GUID) 且带 Modify()
}
```

不要直接往 map 里塞 GUID：`OnVariableAdded` 同时负责 `Modify()`，手写会漏事务标记。
删除控件时对称调用 `OnVariableRemoved`。

### 5.2 根控件

因为走 `FKismetEditorUtilities::CreateBlueprint`（而非工厂），新建的 WBP 里
`WidgetTree` 已存在但 `RootWidget` 为空，**根控件完全由我们按 `rootPanel` 参数创建**，
不存在"先有默认根、再换根、再清理孤儿 BP 变量"那套流程。

- 新建：`rootPanel` 为空时默认 `CanvasPanel`；否则必须是 `UPanelWidget` 派生。
- 已有根：只在类型不符时报错，并提示 `mode=replace` 整树重建（不静默换根，否则子树会丢）。
- **根控件名不可通过本工具改**：`Tree` 的命名体系是 `AllWidgets` 缓存，改名会与缓存脱钩；
  传了不同的根名只给 warning，沿用现有名。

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

## 8. 宿主差异

原设计判断"首版只支持编辑器宿主"，**实测不成立**，已修正：

| 项 | 编辑器宿主 | commandlet 宿主（`-run=AgentBridge`） |
|---|---|---|
| UMGEditor 模块 | 已加载 | 可用（`UnrealEditor-Win64-DebugGame-Cmd.exe`） |
| `CreateBlueprint` | 正常 | 正常 |
| `CompileBlueprint` | 正常 | **正常**（新建与改写后均跑通，0 error 0 ensure） |
| 结论 | 支持 | **支持**，不需要降级分支 |

双宿主惯例因此保持完整。但要注意：commandlet 每次调用都要完整启动引擎（实测约 20–30s），
批量操作应合并进一次 `batch`，不要逐条调用。

## 9. 实施状态

| 阶段 | 内容 | 状态 |
|---|---|---|
| P1 | `Widget/WidgetTreeSchema.h/.cpp`：槽位 typed 写 + 属性反射写 + 槽位快照 | **完成** |
| P2 | `Widget/WidgetTreeWriter.h/.cpp`：解析/建树/差异/绑定校验/编译 | **完成** |
| P3 | `create_widget_blueprint` | **完成** |
| P4 | `apply_widget_tree` + `dryRun` diff | **完成** |
| P5 | `add_widget` / `set_widget_property` / `compile_widget_blueprint` | **完成** |
| P6 | `export_widget_tree` 增 `typed:true`（`slotTyped` / `propsTyped`） | 未做 |

实际代码量：Schema 约 780 行、Writer 约 1090 行、dispatcher 五工具约 480 行。

P6 未做的后果：agent 目前能读（格式化字符串）也能写（typed），但要 round-trip
得自己把读到的 `LayoutData` 字符串翻译成 typed —— 不能机械回灌。这块要在真正需要
"导出→改→回灌"闭环时补。

## 10. 验收标准

1. 用一个带 2 个 `BindWidget` 属性的 C++ 基类（模拟 `GTInventorySlotWidget`），
   全程不打开 UMG 设计器，建出 WBP 并编译通过，`export_widget_tree` 显示 `bindings` 全部 `ok`
2. 故意把控件名写错 → 工具**在写入前**硬失败，且不动资产
3. 搭一个 `CanvasPanel + SizeBox + Overlay + VerticalBox` 的四层嵌套，锚点/内边距与预期一致
4. `dryRun` 重复调用两次结果一致，且资产 `.uasset` 的 mtime 不变
5. 与 5.8 原生工具参数同构（`create_widget_blueprint` / `add_widget` 命名与语义对齐），
   未来若迁移，只需在 dispatcher 里换转发表

### 已完成项

- 验收 1：**通过**。用 `UAgentWidgetBindingFixture`（带 `Title`(必需) 与 `OptionalHint`(可选)
  两个 BindWidget 属性）作父类，全程无设计器：`create(compile=false)` → `apply [Title:TextBlock]`
  → 绑定报告 `Title ok=true`、`OptionalHint` 只给 warning → 编译 `UpToDate`、0 error、0 ensure、已落盘。
- 验收 2：**通过**。同一父类下把控件命名成 `WrongName`，`apply_widget_tree` **硬失败**：
  `BindWidget 必需属性没有对应控件：Title（TObjectPtr<UTextBlock>）。请把控件 name 设成属性名（大小写敏感）`，
  且 `saved` 未出现（未落盘）。
- 验收 3：**通过**。`CanvasPanel → Overlay → (Image, SizeBox → VerticalBox → TextBlock)`
  六节点全部落地，回读确认 `OverlaySlot=Fill/Fill`、`SizeBoxSlot=Center/Center`、
  `VerticalBoxSlot=Padding(8,8,8,8)`、`TextBlockSlot=Padding(0,0,0,6)`、
  `CanvasPanelSlot=anchors(0,0)-(1,1) offsets 0` 全部与输入一致。
- 验收 4：**通过**。`dryRun` 返回 `added` 差异且 `applied=false`、`saved=false`。
- 验收 5：**部分**。工具名与参数与 5.8 同名同义，但未做转发表抽象（等真升级时再抽）。

### 一个必须记住的工作流约束

父类带**必需** BindWidget 属性时，空 WBP 编译必然失败（编译器要求必需绑定存在）。
所以正确顺序是：

```
create_widget_blueprint(compile=false)   ← 空壳建出来，不编译
  → apply_widget_tree(...)                ← 一次把绑定控件建齐，它内部会编译
```

`create_widget_blueprint` 的默认 `compile=true` 在这种父类上会**如设计般失败**，
错误信息就是编译器的 `A required widget binding 'X' is missing`。看到它不要以为工具坏了。

## 11. 实施中对原设计的订正

| # | 原设计 | 实际 | 原因 |
|---|---|---|---|
| 1 | 用 `UWidgetBlueprintFactory`，其 `RootWidgetClass` 私有导致必须换根 | 不用工厂，用 `FKismetEditorUtilities::CreateBlueprint` | 现有 `create_asset` 已走这条路且可用；`WidgetTree` 是构造函数里的默认子对象，根控件从零自建 |
| 2 | 首版只支持编辑器宿主，commandlet 返回明确错误 | commandlet 完全可用 | 实测 `CreateBlueprint` + 编译 + 保存全部正常 |
| 3 | 未提 GUID 登记 | **必做项**，见 §5.1 | 编译器 ensure 校验，漏了会持续刷 ensure 但功能看似正常 |
