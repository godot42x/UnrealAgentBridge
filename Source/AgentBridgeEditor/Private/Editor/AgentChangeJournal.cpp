#include "Editor/AgentChangeJournal.h"

#include "Editor.h"
#include "Engine/Engine.h"
#include "FileHelpers.h"
#include "HAL/FileManager.h"
#include "Misc/DateTime.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

DEFINE_LOG_CATEGORY_STATIC(LogAgentChangeJournal, Log, All);

namespace AgentChangeJournal
{
	namespace
	{
		struct FJournalScope
		{
			FString Scope;
			FString Label;
			FString StartedUtc;
			FString EndedUtc;
			bool bActive = false;
			TArray<FString> BaselineDirty;
			TArray<FString> BaselineMaps;
			TSet<FString> MutatedPackages;
			TArray<FString> MutatedFiles;
			TArray<FString> MutatedTools;
			TArray<FString> UnattributedMutations;
			TSet<FString> TestOwnedAtEnd;
			TArray<FString> DiscardedPackages;
			TSharedPtr<FJsonObject> FinalReport;
		};

		TMap<FString, FJournalScope> GScopes;
		FString GActiveScope;
		int32 GScopeCounter = 0;

		FString NowIso()
		{
			return FDateTime::UtcNow().ToIso8601();
		}

		FString SafeScopeName(const FString& Scope)
		{
			FString Safe;
			for (const TCHAR Ch : Scope)
			{
				Safe.AppendChar(FChar::IsAlnum(Ch) || Ch == TEXT('-') || Ch == TEXT('_') ? Ch : TEXT('_'));
			}
			return Safe.IsEmpty() ? TEXT("journal") : Safe;
		}

		FString ScopeFilePath(const FString& Scope)
		{
			return FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("AgentBridge"),
				TEXT("ChangeJournal"), SafeScopeName(Scope) + TEXT(".json"));
		}

		bool IsLiveEditor(FString& OutError)
		{
			if (IsRunningCommandlet() || !GIsEditor || GEditor == nullptr)
			{
				OutError = TEXT("change journal 需要正在运行的 GUI 编辑器（live 宿主）");
				return false;
			}
			return true;
		}

		void CollectDirty(TArray<FString>& OutContent, TArray<FString>& OutMaps)
		{
			OutContent.Reset();
			OutMaps.Reset();
			TArray<UPackage*> DirtyContent;
			TArray<UPackage*> DirtyMaps;
			UEditorLoadingAndSavingUtils::GetDirtyContentPackages(DirtyContent);
			UEditorLoadingAndSavingUtils::GetDirtyMapPackages(DirtyMaps);
			for (UPackage* Package : DirtyMaps)
			{
				if (Package != nullptr)
				{
					OutMaps.AddUnique(Package->GetName());
				}
			}
			for (UPackage* Package : DirtyContent)
			{
				if (Package != nullptr)
				{
					OutContent.AddUnique(Package->GetName());
				}
			}
			// Maps may also appear in the content list on some editor paths; keep them distinct.
			OutContent.RemoveAll([&OutMaps](const FString& Name)
			{
				return OutMaps.Contains(Name);
			});
		}

		FString NormalizePackageName(const FString& Raw)
		{
			FString Value = Raw.TrimStartAndEnd();
			if (Value.IsEmpty())
			{
				return FString();
			}
			Value.ReplaceInline(TEXT("\\"), TEXT("/"));
			const int32 Dot = Value.Find(TEXT("."), ESearchCase::CaseSensitive, ESearchDir::FromEnd);
			const int32 Slash = Value.Find(TEXT("/"), ESearchCase::CaseSensitive, ESearchDir::FromEnd);
			if (Dot > Slash && Dot > 0)
			{
				Value = Value.Left(Dot);
			}
			return Value;
		}

		FString ExtractPackageArg(const TSharedPtr<FJsonObject>& Args, bool& bOutFile, FString& OutFile)
		{
			bOutFile = false;
			if (!Args.IsValid())
			{
				return FString();
			}
			for (const TCHAR* Field : {TEXT("objectPath"), TEXT("assetPath"), TEXT("packagePath"), TEXT("map")})
			{
				FString Value;
				if (Args->TryGetStringField(Field, Value) && !Value.TrimStartAndEnd().IsEmpty())
				{
					return NormalizePackageName(Value);
				}
			}
			FString PathValue;
			if (Args->TryGetStringField(TEXT("path"), PathValue) && !PathValue.TrimStartAndEnd().IsEmpty())
			{
				if (PathValue.StartsWith(TEXT("/")))
				{
					return NormalizePackageName(PathValue);
				}
				bOutFile = true;
				OutFile = PathValue;
			}
			return FString();
		}

		FJournalScope* FindScope(const FString& Requested)
		{
			if (!Requested.IsEmpty())
			{
				return GScopes.Find(Requested);
			}
			if (!GActiveScope.IsEmpty())
			{
				if (FJournalScope* Active = GScopes.Find(GActiveScope))
				{
					return Active;
				}
			}
			return nullptr;
		}

		TSharedPtr<FJsonObject> BuildReport(FJournalScope& Scope)
		{
			TArray<FString> CurrentContent;
			TArray<FString> CurrentMaps;
			CollectDirty(CurrentContent, CurrentMaps);
			TSet<FString> CurrentSet;
			TSet<FString> CurrentMapSet;
			for (const FString& Name : CurrentContent)
			{
				CurrentSet.Add(Name);
			}
			for (const FString& Name : CurrentMaps)
			{
				CurrentSet.Add(Name);
				CurrentMapSet.Add(Name);
			}
			TSet<FString> BaselineSet;
			for (const FString& Name : Scope.BaselineDirty)
			{
				BaselineSet.Add(Name);
			}
			for (const FString& Name : Scope.BaselineMaps)
			{
				BaselineSet.Add(Name);
			}

			TArray<FString> PreExisting;
			TArray<FString> TestOwned;
			if (Scope.bActive)
			{
				for (const FString& Name : CurrentSet)
				{
					if (BaselineSet.Contains(Name))
					{
						PreExisting.Add(Name);
					}
					else
					{
						TestOwned.Add(Name);
					}
				}
			}
			else
			{
				for (const FString& Name : CurrentSet)
				{
					if (Scope.TestOwnedAtEnd.Contains(Name))
					{
						TestOwned.Add(Name);
					}
					else
					{
						PreExisting.Add(Name);
					}
				}
			}
			PreExisting.Sort();
			TestOwned.Sort();

			TArray<FString> ModifiedPreExisting;
			TArray<TSharedPtr<FJsonValue>> DirtyRows;
			auto AddRow = [&](const FString& Name, bool bPreExisting)
			{
				const bool bModified = Scope.MutatedPackages.Contains(Name);
				if (bPreExisting && bModified)
				{
					ModifiedPreExisting.Add(Name);
				}
				TSharedPtr<FJsonObject> Row = MakeShared<FJsonObject>();
				Row->SetStringField(TEXT("package"), Name);
				Row->SetBoolField(TEXT("isMap"), CurrentMapSet.Contains(Name));
				Row->SetStringField(TEXT("attribution"), bPreExisting ? TEXT("preExisting") : TEXT("test"));
				Row->SetBoolField(TEXT("modifiedDuringSession"), bModified);
				DirtyRows.Add(MakeShared<FJsonValueString>(FString())); // replaced below
				DirtyRows.Last() = MakeShared<FJsonValueObject>(Row);
			};
			for (const FString& Name : PreExisting)
			{
				AddRow(Name, true);
			}
			for (const FString& Name : TestOwned)
			{
				AddRow(Name, false);
			}

			auto ToJsonArray = [](const TArray<FString>& Values)
			{
				TArray<TSharedPtr<FJsonValue>> Array;
				for (const FString& Value : Values)
				{
					Array.Add(MakeShared<FJsonValueString>(Value));
				}
				return Array;
			};

			TArray<FString> Mutated;
			for (const FString& Name : Scope.MutatedPackages)
			{
				Mutated.Add(Name);
			}
			Mutated.Sort();

			TSharedPtr<FJsonObject> Report = MakeShared<FJsonObject>();
			Report->SetStringField(TEXT("scope"), Scope.Scope);
			Report->SetStringField(TEXT("label"), Scope.Label);
			Report->SetBoolField(TEXT("active"), Scope.bActive);
			Report->SetStringField(TEXT("startedUtc"), Scope.StartedUtc);
			Report->SetStringField(TEXT("endedUtc"), Scope.EndedUtc);
			Report->SetArrayField(TEXT("preExistingDirty"), ToJsonArray(PreExisting));
			Report->SetArrayField(TEXT("userDirty"), ToJsonArray(PreExisting));
			Report->SetArrayField(TEXT("testDirty"), ToJsonArray(TestOwned));
			Report->SetArrayField(TEXT("testOwnedDirty"), ToJsonArray(TestOwned));
			Report->SetArrayField(TEXT("modifiedPreExisting"), ToJsonArray(ModifiedPreExisting));
			TArray<FString> MutatedTools = Scope.MutatedTools;
			MutatedTools.Sort();
			TArray<FString> Unattributed = Scope.UnattributedMutations;
			Unattributed.Sort();
			Report->SetArrayField(TEXT("mutatedPackages"), ToJsonArray(Mutated));
			Report->SetArrayField(TEXT("mutatedFiles"), ToJsonArray(Scope.MutatedFiles));
			Report->SetArrayField(TEXT("mutatedTools"), ToJsonArray(MutatedTools));
			Report->SetArrayField(TEXT("unattributedMutations"), ToJsonArray(Unattributed));
			Report->SetBoolField(TEXT("hasUnattributedMutations"), Unattributed.Num() > 0);
			Report->SetArrayField(TEXT("discardedPackages"), ToJsonArray(Scope.DiscardedPackages));
			Report->SetArrayField(TEXT("dirtyPackages"), DirtyRows);
			Report->SetNumberField(TEXT("totalDirty"), PreExisting.Num() + TestOwned.Num());
			Report->SetNumberField(TEXT("preExistingCount"), PreExisting.Num());
			Report->SetNumberField(TEXT("testDirtyCount"), TestOwned.Num());
			Report->SetBoolField(TEXT("hasUserDirty"), PreExisting.Num() > 0);
			Report->SetBoolField(TEXT("hasTestDirty"), TestOwned.Num() > 0);
			return Report;
		}

		void PersistReport(const FJournalScope& Scope, const TSharedPtr<FJsonObject>& Report)
		{
			if (!Report.IsValid())
			{
				return;
			}
			const FString Path = ScopeFilePath(Scope.Scope);
			IFileManager::Get().MakeDirectory(*FPaths::GetPath(Path), true);
			FString Serialized;
			const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Serialized);
			FJsonSerializer::Serialize(Report.ToSharedRef(), Writer);
			const FString Temp = Path + TEXT(".tmp");
			if (FFileHelper::SaveStringToFile(Serialized, *Temp))
			{
				IFileManager::Get().Move(*Path, *Temp, true, true);
			}
		}

		void FinalizeScope(FJournalScope& Scope)
		{
			if (Scope.bActive)
			{
				TSharedPtr<FJsonObject> Report = BuildReport(Scope);
				const TArray<TSharedPtr<FJsonValue>>* TestDirty = nullptr;
				if (Report->TryGetArrayField(TEXT("testDirty"), TestDirty) && TestDirty)
				{
					for (const TSharedPtr<FJsonValue>& Value : *TestDirty)
					{
						FString Name;
						if (Value.IsValid() && Value->TryGetString(Name) && !Name.IsEmpty())
						{
							Scope.TestOwnedAtEnd.Add(Name);
						}
					}
				}
				Scope.bActive = false;
				Scope.EndedUtc = NowIso();
				Report->SetBoolField(TEXT("active"), false);
				Report->SetStringField(TEXT("endedUtc"), Scope.EndedUtc);
				Scope.FinalReport = Report;
				PersistReport(Scope, Report);
				if (GActiveScope == Scope.Scope)
				{
					GActiveScope.Reset();
				}
			}
		}

		TSharedPtr<FJsonObject> CopyJsonObject(const TSharedPtr<FJsonObject>& Source)
		{
			TSharedPtr<FJsonObject> Copy = MakeShared<FJsonObject>();
			if (Source.IsValid())
			{
				for (const auto& Pair : Source->Values)
				{
					Copy->SetField(Pair.Key, Pair.Value);
				}
			}
			return Copy;
		}

		TSharedPtr<FJsonObject> ReportForScope(FJournalScope& Scope, bool& bOutLive)
		{
			// Recompute from the editor's current dirty set even after the scope ended:
			// a human may save/clear edits after the Flow, and dirty-safe close must see
			// that instead of a stale snapshot. Ended scopes classify only packages in
			// TestOwnedAtEnd as test-owned; everything else currently dirty is user-owned.
			TSharedPtr<FJsonObject> Report = BuildReport(Scope);
			if (Scope.bActive)
			{
				PersistReport(Scope, Report);
				bOutLive = true;
			}
			else
			{
				bOutLive = true;
			}
			return Report;
		}

		void CopyReportFields(const TSharedPtr<FJsonObject>& Report, const TSharedPtr<FJsonObject>& Target)
		{
			if (!Report.IsValid() || !Target.IsValid())
			{
				return;
			}
			for (const auto& Pair : Report->Values)
			{
				Target->SetField(Pair.Key, Pair.Value);
			}
		}
	}

	bool Begin(const FString& RequestedScope, const FString& Label,
	           TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		if (!IsLiveEditor(OutError))
		{
			return false;
		}
		// A new Flow's begin closes any previous active scope so its final report is durable.
		if (!GActiveScope.IsEmpty())
		{
			if (FJournalScope* Previous = GScopes.Find(GActiveScope))
			{
				const FString PreviousScope = Previous->Scope;
				FinalizeScope(*Previous);
				// The only way a scope is still active here is a Flow that died without
				// close (the host lease prevents concurrent scopes on one editor). Drop
				// its test-owned dirty flags before snapshotting the new baseline;
				// otherwise crash leftovers would become "user dirty" for the next Flow.
				TSharedPtr<FJsonObject> DiscardData = MakeShared<FJsonObject>();
				FString DiscardError;
				if (!DiscardTestChanges(PreviousScope, DiscardData, DiscardError))
				{
					UE_LOG(LogAgentChangeJournal, Warning,
						TEXT("failed to discard test-owned changes from crashed scope %s: %s"),
						*PreviousScope,
						DiscardError.IsEmpty() ? TEXT("one or more packages could not be cleaned") : *DiscardError);
				}
			}
		}
		FString Scope = RequestedScope.TrimStartAndEnd();
		if (Scope.IsEmpty())
		{
			++GScopeCounter;
			Scope = FString::Printf(TEXT("journal-%s-%d"),
				*FDateTime::UtcNow().ToString(TEXT("%Y%m%d-%H%M%S")), GScopeCounter);
		}
		if (GScopes.Contains(Scope))
		{
			OutError = FString::Printf(TEXT("change journal scope 已存在: %s"), *Scope);
			return false;
		}
		FJournalScope NewScope;
		NewScope.Scope = Scope;
		NewScope.Label = Label;
		NewScope.StartedUtc = NowIso();
		NewScope.bActive = true;
		CollectDirty(NewScope.BaselineDirty, NewScope.BaselineMaps);
		GScopes.Add(Scope, NewScope);
		GActiveScope = Scope;

		FJournalScope& Stored = GScopes.FindChecked(Scope);
		TSharedPtr<FJsonObject> Report = BuildReport(Stored);
		Stored.FinalReport = Report;
		PersistReport(Stored, Report);

		OutData->SetStringField(TEXT("scope"), Scope);
		OutData->SetStringField(TEXT("label"), Label);
		OutData->SetBoolField(TEXT("active"), true);
		OutData->SetStringField(TEXT("startedUtc"), Stored.StartedUtc);
		OutData->SetArrayField(TEXT("preExistingDirty"), Report->GetArrayField(TEXT("preExistingDirty")));
		OutData->SetArrayField(TEXT("baselineDirty"), Report->GetArrayField(TEXT("preExistingDirty")));
		OutData->SetStringField(TEXT("reportPath"), ScopeFilePath(Scope));
		return true;
	}

	bool Report(const FString& RequestedScope, TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		if (!IsLiveEditor(OutError))
		{
			return false;
		}
		FJournalScope* Scope = FindScope(RequestedScope);
		if (Scope == nullptr && RequestedScope.IsEmpty())
		{
			// Latest ended scope (e.g. after Flow finished or failed).
			FString Latest;
			for (const auto& Pair : GScopes)
			{
				if (Latest.IsEmpty() || Pair.Value.StartedUtc > GScopes[Latest].StartedUtc)
				{
					Latest = Pair.Key;
				}
			}
			if (!Latest.IsEmpty())
			{
				Scope = GScopes.Find(Latest);
			}
		}
		if (Scope == nullptr)
		{
			OutError = TEXT("没有可用的 change journal scope；请先调用 change_journal_begin");
			return false;
		}
		bool bLive = false;
		TSharedPtr<FJsonObject> ReportObj = ReportForScope(*Scope, bLive);
		OutData->SetBoolField(TEXT("available"), true);
		OutData->SetBoolField(TEXT("liveState"), bLive);
		OutData->SetStringField(TEXT("reportPath"), ScopeFilePath(Scope->Scope));
		CopyReportFields(ReportObj, OutData);
		OutData->SetObjectField(TEXT("report"), ReportObj);
		return true;
	}

	bool End(const FString& RequestedScope, TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		if (!IsLiveEditor(OutError))
		{
			return false;
		}
		FJournalScope* Scope = FindScope(RequestedScope);
		if (Scope == nullptr)
		{
			OutError = TEXT("没有活动的 change journal scope 可结束");
			return false;
		}
		FinalizeScope(*Scope);
		TSharedPtr<FJsonObject> ReportObj = Scope->FinalReport.IsValid()
			? Scope->FinalReport
			: BuildReport(*Scope);
		OutData->SetBoolField(TEXT("available"), true);
		OutData->SetStringField(TEXT("scope"), Scope->Scope);
		OutData->SetStringField(TEXT("endedUtc"), Scope->EndedUtc);
		OutData->SetStringField(TEXT("reportPath"), ScopeFilePath(Scope->Scope));
		CopyReportFields(ReportObj, OutData);
		OutData->SetObjectField(TEXT("report"), ReportObj);
		return true;
	}

	bool DiscardTestChanges(const FString& RequestedScope,
	                        TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		if (!IsLiveEditor(OutError))
		{
			return false;
		}
		FJournalScope* Scope = FindScope(RequestedScope);
		if (Scope == nullptr && RequestedScope.IsEmpty())
		{
			FString Latest;
			for (const auto& Pair : GScopes)
			{
				if (Latest.IsEmpty() || Pair.Value.StartedUtc > GScopes[Latest].StartedUtc)
				{
					Latest = Pair.Key;
				}
			}
			if (!Latest.IsEmpty())
			{
				Scope = GScopes.Find(Latest);
			}
		}
		if (Scope == nullptr)
		{
			OutError = TEXT("没有可清理的 change journal scope");
			return false;
		}

		bool bLive = false;
		TSharedPtr<FJsonObject> Before = ReportForScope(*Scope, bLive);
		TArray<FString> TestOwned;
		const TArray<TSharedPtr<FJsonValue>>* TestDirty = nullptr;
		if (Before->TryGetArrayField(TEXT("testDirty"), TestDirty) && TestDirty)
		{
			for (const TSharedPtr<FJsonValue>& Value : *TestDirty)
			{
				FString Name;
				if (Value.IsValid() && Value->TryGetString(Name) && !Name.IsEmpty())
				{
					TestOwned.Add(Name);
				}
			}
		}

		TArray<FString> Discarded;
		TArray<FString> Failed;
		for (const FString& Name : TestOwned)
		{
			UPackage* Package = FindPackage(nullptr, *Name);
			if (Package == nullptr)
			{
				// Package names from dirty lists are usually long package names; try root resolve.
				Package = FindPackage(nullptr, *FString::Printf(TEXT("/%s"), *Name));
			}
			if (Package != nullptr)
			{
				Package->SetDirtyFlag(false);
				Discarded.Add(Name);
				Scope->DiscardedPackages.AddUnique(Name);
			}
			else
			{
				Failed.Add(Name);
			}
		}

		TSharedPtr<FJsonObject> After = BuildReport(*Scope);
		if (Scope->bActive)
		{
			Scope->FinalReport = After;
			PersistReport(*Scope, After);
		}

		auto ToJsonArray = [](const TArray<FString>& Values)
		{
			TArray<TSharedPtr<FJsonValue>> Array;
			for (const FString& Value : Values)
			{
				Array.Add(MakeShared<FJsonValueString>(Value));
			}
			return Array;
		};

		OutData->SetBoolField(TEXT("available"), true);
		OutData->SetStringField(TEXT("scope"), Scope->Scope);
		OutData->SetArrayField(TEXT("discarded"), ToJsonArray(Discarded));
		OutData->SetArrayField(TEXT("failed"), ToJsonArray(Failed));
		OutData->SetNumberField(TEXT("discardedCount"), Discarded.Num());
		CopyReportFields(After, OutData);
		OutData->SetObjectField(TEXT("report"), After);
		return Failed.Num() == 0;
	}

	FJournalMutationClassification ClassifyToolMutation(
		const FString& Tool, const TSharedPtr<FJsonObject>& Args)
	{
		FJournalMutationClassification Result;
		// Tools that never write UObject/package state. Anything not listed here is
		// treated as a potential mutation: either its package/file argument is
		// attributed, or the tool is recorded as an unattributed mutation so callers
		// can apply a conservative dirty-close policy.
		static const TSet<FString> NonMutationTools = {
			TEXT("ping"), TEXT("editor_state"),
			TEXT("pie_state"), TEXT("pie_start"), TEXT("pie_stop"),
			TEXT("game_actors"), TEXT("game_object"), TEXT("game_components"),
			TEXT("game_exec"), TEXT("game_trace"), TEXT("game_input"), TEXT("game_input_bindings"),
			TEXT("game_screenshot"), TEXT("game_reflect"), TEXT("game_object_json"),
			TEXT("game_subsystem_json"), TEXT("close_editor"),
			TEXT("list_assets"), TEXT("list_row_structs"), TEXT("export_asset"),
			TEXT("export_widget_tree"), TEXT("find_blueprints"),
			TEXT("hot_reload"), TEXT("hot_reload_status"), TEXT("open_tab"),
			TEXT("slate_input"), TEXT("slate_screenshot"), TEXT("slate_dump"),
			TEXT("change_journal_begin"), TEXT("change_journal_report"),
			TEXT("change_journal_end"), TEXT("change_journal_discard_test_changes"),
			TEXT("overlay_state"), TEXT("overlay_configure"),
			TEXT("log_tail"), TEXT("loaded_dlls"), TEXT("batch"),
		};
		if (NonMutationTools.Contains(Tool))
		{
			return Result;
		}
		bool bDryRun = false;
		if (Args.IsValid() && Args->TryGetBoolField(TEXT("dryRun"), bDryRun) && bDryRun)
		{
			return Result;
		}
		bool bFile = false;
		FString FilePath;
		Result.Package = ExtractPackageArg(Args, bFile, FilePath);
		if (!Result.Package.IsEmpty())
		{
			Result.Kind = EJournalMutationKind::Attributed;
		}
		if (bFile && !FilePath.IsEmpty())
		{
			Result.File = FilePath;
			Result.Kind = EJournalMutationKind::Attributed;
		}
		if (Result.Kind == EJournalMutationKind::Ignored)
		{
			// editor_exec/run_python and any future write-capable tool: we know a
			// write-capable tool ran successfully but cannot extract a package/file.
			Result.Kind = EJournalMutationKind::Unattributed;
		}
		return Result;
	}

	void RecordMutationForTool(const FString& Tool, const TSharedPtr<FJsonObject>& Args)
	{
		if (GActiveScope.IsEmpty())
		{
			return;
		}
		const FJournalMutationClassification Classification = ClassifyToolMutation(Tool, Args);
		if (Classification.Kind == EJournalMutationKind::Ignored)
		{
			return;
		}
		FJournalScope* Scope = GScopes.Find(GActiveScope);
		if (Scope == nullptr || !Scope->bActive)
		{
			return;
		}
		if (Classification.Kind == EJournalMutationKind::Attributed)
		{
			if (!Classification.Package.IsEmpty())
			{
				Scope->MutatedPackages.Add(Classification.Package);
			}
			if (!Classification.File.IsEmpty())
			{
				Scope->MutatedFiles.AddUnique(Classification.File);
			}
			Scope->MutatedTools.AddUnique(Tool);
		}
		else
		{
			Scope->UnattributedMutations.AddUnique(Tool);
		}
	}

	void AppendEditorStateSummary(const TSharedPtr<FJsonObject>& OutData)
	{
		if (!OutData.IsValid())
		{
			return;
		}
		FJournalScope* Scope = FindScope(FString());
		if (Scope == nullptr)
		{
			// Include the latest persisted scope when the active one already ended.
			FString Latest;
			for (const auto& Pair : GScopes)
			{
				if (Latest.IsEmpty() || Pair.Value.StartedUtc > GScopes[Latest].StartedUtc)
				{
					Latest = Pair.Key;
				}
			}
			if (!Latest.IsEmpty())
			{
				Scope = GScopes.Find(Latest);
			}
		}
		TSharedPtr<FJsonObject> Summary = MakeShared<FJsonObject>();
		if (Scope == nullptr)
		{
			Summary->SetStringField(TEXT("scope"), FString());
			Summary->SetBoolField(TEXT("available"), false);
			Summary->SetBoolField(TEXT("active"), false);
			Summary->SetArrayField(TEXT("preExistingDirty"), TArray<TSharedPtr<FJsonValue>>());
			Summary->SetArrayField(TEXT("testDirty"), TArray<TSharedPtr<FJsonValue>>());
			OutData->SetObjectField(TEXT("changeJournal"), Summary);
			return;
		}
		bool bLive = false;
		TSharedPtr<FJsonObject> Report = ReportForScope(*Scope, bLive);
		Summary->SetStringField(TEXT("scope"), Scope->Scope);
		Summary->SetBoolField(TEXT("available"), true);
		Summary->SetBoolField(TEXT("active"), Scope->bActive);
		Summary->SetBoolField(TEXT("liveState"), bLive);
		for (const TCHAR* Field : {TEXT("preExistingDirty"), TEXT("testDirty"),
			TEXT("modifiedPreExisting"), TEXT("mutatedPackages"), TEXT("mutatedFiles"),
			TEXT("mutatedTools"), TEXT("unattributedMutations"), TEXT("hasUnattributedMutations"),
			TEXT("preExistingCount"), TEXT("testDirtyCount"),
			TEXT("hasUserDirty"), TEXT("hasTestDirty")})
		{
			const TSharedPtr<FJsonValue>* Value = Report->Values.Find(Field);
			if (Value != nullptr && Value->IsValid())
			{
				Summary->SetField(Field, *Value);
			}
		}
		OutData->SetObjectField(TEXT("changeJournal"), Summary);
	}
}
