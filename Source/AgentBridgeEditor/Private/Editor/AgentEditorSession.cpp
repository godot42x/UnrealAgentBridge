#include "Editor/AgentEditorSession.h"

#include "Bridge/AgentToolRegistry.h"
#include "Editor/AgentDesktopOverlay.h"
#include "Overlay/AgentOverlay.h"
#include "World/AgentGameRuntime.h"
#include "Camera/PlayerCameraManager.h"
#include "Components/CapsuleComponent.h"
#include "Dom/JsonValue.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "FileHelpers.h"
#include "GameFramework/Character.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "PlayInEditorDataTypes.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

DEFINE_LOG_CATEGORY_STATIC(LogAgentSession, Log, All);

namespace AgentEditorSession
{
	namespace
	{
		FString GetStringArg(const TSharedPtr<FJsonObject>& Args, const TCHAR* Field, const FString& Default = FString())
		{
			const FString FieldName(Field);
			FString Value;
			if (Args.IsValid() && Args->TryGetStringField(FieldName, Value) && !Value.IsEmpty())
			{
				return Value;
			}
			return Default;
		}

		bool GetBoolArg(const TSharedPtr<FJsonObject>& Args, const TCHAR* Field, bool Default)
		{
			const FString FieldName(Field);
			bool Value = false;
			if (Args.IsValid() && Args->TryGetBoolField(FieldName, Value))
			{
				return Value;
			}
			return Default;
		}

		int32 GetIntArg(const TSharedPtr<FJsonObject>& Args, const TCHAR* Field, int32 Default)
		{
			double Value = 0.0;
			if (Args.IsValid() && Args->TryGetNumberField(FString(Field), Value))
			{
				return static_cast<int32>(Value);
			}
			return Default;
		}

		bool GetNumberArg(const TSharedPtr<FJsonObject>& Args, const TCHAR* Field, double& OutValue)
		{
			return Args.IsValid() && Args->TryGetNumberField(FString(Field), OutValue);
		}

		TSharedPtr<FJsonObject> VectorToJson(const FVector& Value)
		{
			TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
			Obj->SetNumberField(TEXT("x"), Value.X);
			Obj->SetNumberField(TEXT("y"), Value.Y);
			Obj->SetNumberField(TEXT("z"), Value.Z);
			return Obj;
		}

		TSharedPtr<FJsonObject> RotatorToJson(const FRotator& Value)
		{
			TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
			Obj->SetNumberField(TEXT("pitch"), FRotator::NormalizeAxis(Value.Pitch));
			Obj->SetNumberField(TEXT("yaw"), FRotator::NormalizeAxis(Value.Yaw));
			Obj->SetNumberField(TEXT("roll"), FRotator::NormalizeAxis(Value.Roll));
			return Obj;
		}

		bool ParseVectorValue(const TSharedPtr<FJsonValue>& Value, FVector& OutValue)
		{
			if (!Value.IsValid())
			{
				return false;
			}
			const TSharedPtr<FJsonObject>* Obj = nullptr;
			if (Value->TryGetObject(Obj) && Obj && Obj->IsValid())
			{
				double X = 0.0, Y = 0.0, Z = 0.0;
				if (!(*Obj)->TryGetNumberField(TEXT("x"), X)
					|| !(*Obj)->TryGetNumberField(TEXT("y"), Y)
					|| !(*Obj)->TryGetNumberField(TEXT("z"), Z))
				{
					return false;
				}
				OutValue = FVector(X, Y, Z);
				return true;
			}
			const TArray<TSharedPtr<FJsonValue>>* Arr = nullptr;
			if (Value->TryGetArray(Arr) && Arr && Arr->Num() == 3)
			{
				double X = 0.0, Y = 0.0, Z = 0.0;
				if (!(*Arr)[0]->TryGetNumber(X) || !(*Arr)[1]->TryGetNumber(Y) || !(*Arr)[2]->TryGetNumber(Z))
				{
					return false;
				}
				OutValue = FVector(X, Y, Z);
				return true;
			}
			return false;
		}

		bool ParseVectorField(const TSharedPtr<FJsonObject>& Args, const TCHAR* Field, FVector& OutValue)
		{
			if (!Args.IsValid())
			{
				return false;
			}
			const TSharedPtr<FJsonValue>* Value = Args->Values.Find(FString(Field));
			return Value && Value->IsValid() && ParseVectorValue(*Value, OutValue);
		}

		bool ParseRotatorValue(const TSharedPtr<FJsonValue>& Value, FRotator& OutValue)
		{
			if (!Value.IsValid())
			{
				return false;
			}
			const TSharedPtr<FJsonObject>* Obj = nullptr;
			if (Value->TryGetObject(Obj) && Obj && Obj->IsValid())
			{
				double Pitch = 0.0, Yaw = 0.0, Roll = 0.0;
				if (!(*Obj)->TryGetNumberField(TEXT("pitch"), Pitch)
					|| !(*Obj)->TryGetNumberField(TEXT("yaw"), Yaw)
					|| !(*Obj)->TryGetNumberField(TEXT("roll"), Roll))
				{
					return false;
				}
				OutValue = FRotator(Pitch, Yaw, Roll);
				return true;
			}
			const TArray<TSharedPtr<FJsonValue>>* Arr = nullptr;
			if (Value->TryGetArray(Arr) && Arr && Arr->Num() == 3)
			{
				double Pitch = 0.0, Yaw = 0.0, Roll = 0.0;
				if (!(*Arr)[0]->TryGetNumber(Pitch) || !(*Arr)[1]->TryGetNumber(Yaw) || !(*Arr)[2]->TryGetNumber(Roll))
				{
					return false;
				}
				OutValue = FRotator(Pitch, Yaw, Roll);
				return true;
			}
			return false;
		}

		bool ParseRotatorField(const TSharedPtr<FJsonObject>& Args, const TCHAR* Field, FRotator& OutValue)
		{
			if (!Args.IsValid())
			{
				return false;
			}
			const TSharedPtr<FJsonValue>* Value = Args->Values.Find(FString(Field));
			return Value && Value->IsValid() && ParseRotatorValue(*Value, OutValue);
		}
		bool RequireLiveEditor(FString& OutError)
		{
			if (IsRunningCommandlet() || GEditor == nullptr)
			{
				OutError = TEXT("该工具需要正在运行的 GUI 编辑器（live 宿主）；commandlet / 无编辑器宿主不可用。");
				return false;
			}
			return true;
		}

		UWorld* GetPieWorld()
		{
			if (GEditor == nullptr)
			{
				return nullptr;
			}
			FWorldContext* Context = GEditor->GetPIEWorldContext();
			return Context ? Context->World() : nullptr;
		}
		void CollectDirtyPackageNames(TArray<FString>& OutNames)
		{
			TArray<UPackage*> DirtyContent;
			TArray<UPackage*> DirtyMaps;
			UEditorLoadingAndSavingUtils::GetDirtyContentPackages(DirtyContent);
			UEditorLoadingAndSavingUtils::GetDirtyMapPackages(DirtyMaps);
			for (UPackage* Package : DirtyMaps)
			{
				if (Package != nullptr)
				{
					OutNames.AddUnique(Package->GetName());
				}
			}
			for (UPackage* Package : DirtyContent)
			{
				if (Package != nullptr)
				{
					OutNames.AddUnique(Package->GetName());
				}
			}
		}

		FString NormalizePackageName(const FString& InName)
		{
			FString Result = InName;
			int32 DotIndex = INDEX_NONE;
			if (Result.FindChar(TEXT('.'), DotIndex))
			{
				Result = Result.Left(DotIndex);
			}
			Result.ReplaceInline(TEXT("\\"), TEXT("/"));
			if (Result.EndsWith(TEXT(".umap"), ESearchCase::IgnoreCase))
			{
				Result.LeftChopInline(5);
			}
			return Result;
		}
		void GetControllerViewPoint(APlayerController* Controller, FVector& OutLocation, FRotator& OutRotation)
		{
			OutLocation = FVector::ZeroVector;
			OutRotation = FRotator::ZeroRotator;
			if (!IsValid(Controller))
			{
				return;
			}
			if (APlayerCameraManager* CameraManager = Controller->PlayerCameraManager)
			{
				const FVector CameraLocation = CameraManager->GetCameraLocation();
				const FRotator CameraRotation = CameraManager->GetCameraRotation();
				if (!CameraLocation.IsNearlyZero() || !CameraRotation.IsNearlyZero())
				{
					OutLocation = CameraLocation;
					OutRotation = CameraRotation;
					return;
				}
			}
			if (APawn* Pawn = Controller->GetPawn())
			{
				OutLocation = Pawn->GetPawnViewLocation();
				OutRotation = Controller->GetControlRotation();
				return;
			}
			Controller->GetPlayerViewPoint(OutLocation, OutRotation);
		}

		/** Optional project camera curve; configured under [AgentBridge] in project ini. */
		FString ConfiguredCameraOffsetCurve()
		{
			FString Path;
			if (GConfig != nullptr
				&& GConfig->GetString(TEXT("AgentBridge"), TEXT("CameraOffsetCurve"), Path, GGameIni))
			{
				return Path.TrimStartAndEnd();
			}
			return FString();
		}

		FVector GetCameraPivotLocation(APawn* Pawn)
		{
			if (Pawn == nullptr)
			{
				return FVector::ZeroVector;
			}
			if (const ACharacter* Character = Cast<ACharacter>(Pawn))
			{
				const ACharacter* CharacterCDO = Character->GetClass()->GetDefaultObject<ACharacter>();
				const UCapsuleComponent* Capsule = Character->GetCapsuleComponent();
				const UCapsuleComponent* DefaultCapsule = CharacterCDO ? CharacterCDO->GetCapsuleComponent() : nullptr;
				if (CharacterCDO && Capsule && DefaultCapsule)
				{
					const float HeightAdjustment =
						(DefaultCapsule->GetUnscaledCapsuleHalfHeight() - Capsule->GetUnscaledCapsuleHalfHeight())
						+ CharacterCDO->BaseEyeHeight;
					return Character->GetActorLocation() + FVector::UpVector * HeightAdjustment;
				}
			}
			return Pawn->GetPawnViewLocation();
		}
	}
	bool EditorOpenMap(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		if (!RequireLiveEditor(OutError))
		{
			return false;
		}
		if (GEditor->IsPlaySessionInProgress())
		{
			OutError = TEXT("PIE 正在运行或已排队；请先 pie_stop 并等待 pie_state.pieRunning=false，再切换编辑地图。");
			return false;
		}
		FString MapPackage = NormalizePackageName(GetStringArg(Args, TEXT("map")));
		if (MapPackage.IsEmpty())
		{
			OutError = TEXT("缺少必填参数 map（长包路径，如 /Game/Maps/L_Main）");
			return false;
		}
		if (!MapPackage.StartsWith(TEXT("/")))
		{
			OutError = FString::Printf(
				TEXT("map 必须是长包路径（以 / 开头，例如 /Game/Maps/L_Main），收到: %s"),
				*MapPackage);
			return false;
		}
		UWorld* EditorWorld = GEditor->GetEditorWorldContext().World();
		const FString CurrentPackage = EditorWorld && EditorWorld->GetOutermost()
			? NormalizePackageName(EditorWorld->GetOutermost()->GetName())
			: FString();

		if (CurrentPackage.Equals(MapPackage, ESearchCase::IgnoreCase))
		{
			OutData->SetStringField(TEXT("map"), MapPackage);
			OutData->SetStringField(TEXT("world"), EditorWorld ? EditorWorld->GetName() : FString());
			OutData->SetBoolField(TEXT("alreadyLoaded"), true);
			OutData->SetBoolField(TEXT("loaded"), true);
			return true;
		}

		TArray<FString> DirtyNames;
		CollectDirtyPackageNames(DirtyNames);
		if (DirtyNames.Num() > 0)
		{
			FString Listed;
			for (int32 Index = 0; Index < DirtyNames.Num() && Index < 10; ++Index)
			{
				Listed += (Index > 0 ? TEXT(", ") : TEXT("")) + DirtyNames[Index];
			}
			OutError = FString::Printf(
				TEXT("编辑器有 %d 个未保存修改，拒绝自动切换地图（避免丢用户工作）：%s。请先手动保存，或让用户确认后保存再重试。"),
				DirtyNames.Num(), *Listed);
			return false;
		}

		const FString MapFilename = FPackageName::LongPackageNameToFilename(
			MapPackage, FPackageName::GetMapPackageExtension());
		if (!FEditorFileUtils::LoadMap(MapFilename, false, false))
		{
			OutError = FString::Printf(TEXT("加载地图失败: %s（%s）"), *MapPackage, *MapFilename);
			return false;
		}
		EditorWorld = GEditor->GetEditorWorldContext().World();
		if (EditorWorld == nullptr)
		{
			OutError = TEXT("LoadMap 返回成功但编辑器世界为空");
			return false;
		}
		const FString LoadedPackage = EditorWorld->GetOutermost()
			? NormalizePackageName(EditorWorld->GetOutermost()->GetName())
			: FString();
		if (!LoadedPackage.Equals(MapPackage, ESearchCase::IgnoreCase))
		{
			OutError = FString::Printf(TEXT("LoadMap 后编辑器世界是 %s，与目标 %s 不一致"), *LoadedPackage, *MapPackage);
			return false;
		}

		OutData->SetStringField(TEXT("map"), MapPackage);
		OutData->SetStringField(TEXT("world"), EditorWorld->GetName());
		OutData->SetBoolField(TEXT("alreadyLoaded"), false);
		OutData->SetBoolField(TEXT("loaded"), true);
		return true;
	}

	bool PieStart(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		if (!RequireLiveEditor(OutError))
		{
			return false;
		}
		if (GEditor->IsPlaySessionInProgress())
		{
			OutError = TEXT("PIE 已经在运行或已排队；先处理现有会话（pie_state / pie_stop），不要重复启动。");
			return false;
		}

		FRequestPlaySessionParams Params;
		Params.SessionDestination = EPlaySessionDestinationType::InProcess;
		Params.WorldType = EPlaySessionWorldType::PlayInEditor;
		Params.bAllowOnlineSubsystem = false;

		const FString MapPackage = NormalizePackageName(GetStringArg(Args, TEXT("map")));
		if (!MapPackage.IsEmpty())
		{
			Params.GlobalMapOverride = MapPackage;
		}

		FVector StartLocation;
		if (ParseVectorField(Args, TEXT("start_location"), StartLocation))
		{
			Params.StartLocation = StartLocation;
			OutData->SetObjectField(TEXT("startLocation"), VectorToJson(StartLocation));
		}
		FRotator StartRotation;
		if (ParseRotatorField(Args, TEXT("start_rotation"), StartRotation))
		{
			Params.StartRotation = StartRotation;
			OutData->SetObjectField(TEXT("startRotation"), RotatorToJson(StartRotation));
		}

		GEditor->RequestPlaySession(Params);
		UE_LOG(LogAgentSession, Display, TEXT("[AgentSession] RequestPlaySession mapOverride=%s"), *MapPackage);
		OutData->SetBoolField(TEXT("requested"), true);
		OutData->SetBoolField(TEXT("queued"), GEditor->IsPlaySessionRequestQueued());
		if (!MapPackage.IsEmpty())
		{
			OutData->SetStringField(TEXT("map"), MapPackage);
		}
		return true;
	}

	bool PieStop(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		if (!RequireLiveEditor(OutError))
		{
			return false;
		}
		const bool bRunningOrQueued = GEditor->IsPlaySessionInProgress();
		if (bRunningOrQueued)
		{
			GEditor->RequestEndPlayMap();
			AgentOverlay::NotifyGameStopped();
			AgentDesktopOverlay::Hide();
		}
		OutData->SetBoolField(TEXT("wasRunning"), bRunningOrQueued);
		OutData->SetBoolField(TEXT("requested"), bRunningOrQueued);
		OutData->SetBoolField(TEXT("queued"), GEditor->ShouldEndPlayMap());
		return true;
	}

	bool PieState(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		if (!RequireLiveEditor(OutError))
		{
			return false;
		}
		const bool bPlaying = GEditor->IsPlayingSessionInEditor();
		const bool bQueued = GEditor->IsPlaySessionRequestQueued();
		OutData->SetBoolField(TEXT("editorOpen"), true);
		OutData->SetBoolField(TEXT("pieRunning"), GEditor->IsPlaySessionInProgress());
		OutData->SetBoolField(TEXT("pieActive"), bPlaying);
		OutData->SetBoolField(TEXT("pieQueued"), bQueued);
		OutData->SetBoolField(TEXT("simulating"), GEditor->IsSimulatingInEditor());

		UWorld* EditorWorld = GEditor->GetEditorWorldContext().World();
		if (EditorWorld != nullptr)
		{
			TSharedPtr<FJsonObject> Editor = MakeShared<FJsonObject>();
			Editor->SetStringField(TEXT("map"), EditorWorld->GetMapName());
			Editor->SetStringField(TEXT("package"), EditorWorld->GetOutermost() ? EditorWorld->GetOutermost()->GetName() : FString());
			Editor->SetStringField(TEXT("world"), EditorWorld->GetName());
			if (AWorldSettings* Settings = EditorWorld->GetWorldSettings())
			{
				Editor->SetStringField(TEXT("worldSettingsClass"), Settings->GetClass()->GetName());
			}
			OutData->SetObjectField(TEXT("editor"), Editor);
		}

		return AgentGame::GameState(Args, OutData, OutError);
	}
}
