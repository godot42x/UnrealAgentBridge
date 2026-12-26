#include "Editor/AgentChangeJournal.h"

#include "Dom/JsonObject.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "Misc/AutomationTest.h"
#include "HAL/PlatformTime.h"
#include "Misc/DateTime.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
	TSharedPtr<FJsonObject> MakeArgs(const TMap<FString, FString>& Strings, bool bDryRun = false)
	{
		TSharedPtr<FJsonObject> Args = MakeShared<FJsonObject>();
		for (const TPair<FString, FString>& Pair : Strings)
		{
			Args->SetStringField(Pair.Key, Pair.Value);
		}
		if (bDryRun)
		{
			Args->SetBoolField(TEXT("dryRun"), true);
		}
		return Args;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAgentChangeJournalClassificationTest,
	"AgentBridge.ChangeJournal.ClassifyToolMutation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FAgentChangeJournalClassificationTest::RunTest(const FString& Parameters)
{
	using AgentChangeJournal::ClassifyToolMutation;
	using AgentChangeJournal::EJournalMutationKind;

	// Read-only/non-package tools and batch wrappers are ignored: batch sub-calls are
	// recorded individually by AgentTools::ToolBatch, so recording the wrapper would
	// double-count/dilute attribution.
	TestEqual(TEXT("ping is ignored"),
		ClassifyToolMutation(TEXT("ping"), MakeArgs({})).Kind, EJournalMutationKind::Ignored);
	TestEqual(TEXT("editor_state is ignored"),
		ClassifyToolMutation(TEXT("editor_state"), MakeArgs({})).Kind, EJournalMutationKind::Ignored);
	TestEqual(TEXT("batch wrapper is ignored"),
		ClassifyToolMutation(TEXT("batch"), MakeArgs({})).Kind, EJournalMutationKind::Ignored);
	TestEqual(TEXT("pie_start is ignored"),
		ClassifyToolMutation(TEXT("pie_start"), MakeArgs({})).Kind, EJournalMutationKind::Ignored);

	// dryRun must never attribute a mutation, even for known write tools.
	TestEqual(TEXT("dryRun write tool is ignored"),
		ClassifyToolMutation(
			TEXT("set_object_property"),
			MakeArgs({{TEXT("objectPath"), TEXT("/Game/Test/DT_X")}}, true)).Kind,
		EJournalMutationKind::Ignored);

	// Package-addressed write tools are attributed after stripping the object suffix.
	{
		const auto Result = ClassifyToolMutation(
			TEXT("set_object_property"),
			MakeArgs({{TEXT("objectPath"), TEXT("/Game/Test/DT_X.DT_X")}}));
		TestEqual(TEXT("set_object_property is attributed"), Result.Kind, EJournalMutationKind::Attributed);
		TestEqual(TEXT("object suffix is stripped"), Result.Package, FString(TEXT("/Game/Test/DT_X")));
	}
	{
		const auto Result = ClassifyToolMutation(
			TEXT("create_asset"),
			MakeArgs({{TEXT("objectPath"), TEXT("/Game/Test/DA_X")}}));
		TestEqual(TEXT("create_asset is attributed"), Result.Kind, EJournalMutationKind::Attributed);
		TestEqual(TEXT("create_asset package captured"), Result.Package, FString(TEXT("/Game/Test/DA_X")));
	}
	{
		const auto Result = ClassifyToolMutation(
			TEXT("set_widget_property"),
			MakeArgs({{TEXT("assetPath"), TEXT("/Game/UI/WBP_X")}}));
		TestEqual(TEXT("set_widget_property is attributed"), Result.Kind, EJournalMutationKind::Attributed);
		TestEqual(TEXT("widget asset package captured"), Result.Package, FString(TEXT("/Game/UI/WBP_X")));
	}

	// File-path writes record the file; /Game paths are packages.
	{
		const auto Result = ClassifyToolMutation(
			TEXT("import_asset"),
			MakeArgs({{TEXT("path"), TEXT("D:/Temp/Export/DT_X.json")}}));
		TestEqual(TEXT("import_asset file write attributed"), Result.Kind, EJournalMutationKind::Attributed);
		TestEqual(TEXT("import_asset file captured"), Result.File, FString(TEXT("D:/Temp/Export/DT_X.json")));
		TestTrue(TEXT("file write has empty package"), Result.Package.IsEmpty());
	}
	{
		const auto Result = ClassifyToolMutation(
			TEXT("import_asset"),
			MakeArgs({{TEXT("path"), TEXT("/Game/Test/DT_X")}}));
		TestEqual(TEXT("import_asset package write attributed"), Result.Kind, EJournalMutationKind::Attributed);
		TestEqual(TEXT("import_asset package captured"), Result.Package, FString(TEXT("/Game/Test/DT_X")));
	}

	// Dynamic write paths that cannot name their target must be conservative.
	TestEqual(TEXT("run_python is unattributed"),
		ClassifyToolMutation(TEXT("run_python"), MakeArgs({{TEXT("code"), TEXT("print(1)")}})).Kind,
		EJournalMutationKind::Unattributed);
	TestEqual(TEXT("editor_exec is unattributed"),
		ClassifyToolMutation(TEXT("editor_exec"), MakeArgs({{TEXT("cmd"), TEXT("stat fps")}})).Kind,
		EJournalMutationKind::Unattributed);
	TestEqual(TEXT("unknown future write tool is unattributed"),
		ClassifyToolMutation(TEXT("future_mutator"), MakeArgs({})).Kind,
		EJournalMutationKind::Unattributed);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAgentChangeJournalLiveScopeTest,
	"AgentBridge.ChangeJournal.LiveScopeCrashRecovery",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FAgentChangeJournalLiveScopeTest::RunTest(const FString& Parameters)
{
	// Begin/Report/End require a running GUI editor (not a commandlet). When the
	// automation runner is headless, report the skip explicitly instead of failing.
	if (IsRunningCommandlet() || !GIsEditor || GEditor == nullptr)
	{
		AddInfo(TEXT("skipped: change journal requires a live GUI editor"));
		return true;
	}

	const FString Suffix = FDateTime::UtcNow().ToString(TEXT("%Y%m%d-%H%M%S")) + TEXT("-")
		+ FString::FromInt(FPlatformTime::Cycles64());
	const FString ScopeA = TEXT("automation-a-") + Suffix;
	const FString ScopeB = TEXT("automation-b-") + Suffix;

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	FString Error;
	TestTrue(TEXT("begin scope A"), AgentChangeJournal::Begin(ScopeA, TEXT("automation A"), Data, Error));
	TestEqual(TEXT("scope A is active"), Data->GetBoolField(TEXT("active")), true);

	// Beginning B while A is still active models a Flow that died without closing:
	// A must be finalized, its test-owned leftovers cleaned, and B becomes active.
	Data = MakeShared<FJsonObject>();
	TestTrue(TEXT("begin scope B over crashed A"), AgentChangeJournal::Begin(ScopeB, TEXT("automation B"), Data, Error));
	TestEqual(TEXT("scope B is active"), Data->GetBoolField(TEXT("active")), true);

	TSharedPtr<FJsonObject> ReportA = MakeShared<FJsonObject>();
	TestTrue(TEXT("report finalized scope A"), AgentChangeJournal::Report(ScopeA, ReportA, Error));
	TestEqual(TEXT("crashed scope A is no longer active"), ReportA->GetBoolField(TEXT("active")), false);

	TSharedPtr<FJsonObject> EndA = MakeShared<FJsonObject>();
	TestTrue(TEXT("end is idempotent for finalized A"), AgentChangeJournal::End(ScopeA, EndA, Error));
	TestEqual(TEXT("scope A stayed ended"), EndA->GetBoolField(TEXT("active")), false);

	TSharedPtr<FJsonObject> EndB = MakeShared<FJsonObject>();
	TestTrue(TEXT("end scope B"), AgentChangeJournal::End(ScopeB, EndB, Error));
	TestEqual(TEXT("scope B ended"), EndB->GetBoolField(TEXT("active")), false);

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
