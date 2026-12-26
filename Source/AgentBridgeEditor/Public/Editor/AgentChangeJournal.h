#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"

/**
 * Test-owned asset/file change journal.
 *
 * A Flow opens a scope before its steps and ends it when the Flow finishes. The scope
 * snapshots the dirty packages that already existed (user edits) and records mutations
 * performed through AgentBridge tools, so the editor can classify current dirty state
 * into pre-existing user dirty items vs test-owned dirty items. Reports are persisted
 * under Saved/AgentBridge/ChangeJournal so lifecycle/dirty-safe-close can query them
 * while the warm editor stays open.
 */
namespace AgentChangeJournal
{
	/** How a successful AgentBridge tool call is attributed by the change journal. */
	enum class EJournalMutationKind : uint8
	{
		/** Never mutates editor/package state, or is a dryRun/no-op wrapper. */
		Ignored,
		/** Write tool whose argument names a package or file. */
		Attributed,
		/** Write-capable tool whose target cannot be extracted (e.g. run_python). */
		Unattributed,
	};

	struct FJournalMutationClassification
	{
		EJournalMutationKind Kind = EJournalMutationKind::Ignored;
		FString Package;
		FString File;
	};

	/** Pure classification of a successful tool call; exported for unit tests and callers. */
	FJournalMutationClassification ClassifyToolMutation(
		const FString& Tool, const TSharedPtr<FJsonObject>& Args);

	/** Start a new journal scope (ends any previous active scope first). Live editor only. */
	bool Begin(const FString& Scope, const FString& Label,
	           TSharedPtr<FJsonObject>& OutData, FString& OutError);

	/** Current classification for an active or ended scope; latest/active when Scope is empty. */
	bool Report(const FString& Scope, TSharedPtr<FJsonObject>& OutData, FString& OutError);

	/** End a scope, snapshot its final classification and persist the report. */
	bool End(const FString& Scope, TSharedPtr<FJsonObject>& OutData, FString& OutError);

	/** Clear dirty flags for test-owned dirty packages only; user dirty packages are untouched. */
	bool DiscardTestChanges(const FString& Scope,
	                        TSharedPtr<FJsonObject>& OutData, FString& OutError);

	/** Record a mutation inferred from a successful AgentBridge write tool call. */
	void RecordMutationForTool(const FString& Tool, const TSharedPtr<FJsonObject>& Args);

	/** Add a compact changeJournal summary to editor_state output. */
	void AppendEditorStateSummary(const TSharedPtr<FJsonObject>& OutData);
}
