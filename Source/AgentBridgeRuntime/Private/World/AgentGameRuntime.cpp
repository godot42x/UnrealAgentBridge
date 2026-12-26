#include "World/AgentGameRuntime.h"

#include "Bridge/AgentToolRegistry.h"
#include "Overlay/AgentOverlay.h"
#include "Framework/Application/SlateApplication.h"
#include "ImageUtils.h"
#include "Widgets/SViewport.h"
#include "Camera/PlayerCameraManager.h"
#include "Camera/CameraComponent.h"
#include "Components/ActorComponent.h"
#include "Components/CapsuleComponent.h"
#include "Components/SceneComponent.h"
#include "Curves/CurveVector.h"
#include "Dom/JsonValue.h"
#include "EnhancedActionKeyMapping.h"
#include "EnhancedInputSubsystems.h"
#include "EnhancedPlayerInput.h"
#include "Engine/Engine.h"
#include "Engine/GameViewportClient.h"
#include "Engine/LocalPlayer.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/GameModeBase.h"
#include "GameFramework/GameStateBase.h"
#include "GameFramework/Character.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/SpringArmComponent.h"
#include "GenericPlatform/GenericPlatformInputDeviceMapper.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "InputAction.h"
#include "InputCoreTypes.h"
#include "InputKeyEventArgs.h"
#include "InputMappingContext.h"
#include "InputModifiers.h"
#include "InputTriggers.h"
#include "Kismet/GameplayStatics.h"
#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/DateTime.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "StructUtils/InstancedStruct.h"
#include "Subsystems/WorldSubsystem.h"
#include "TimerManager.h"
#include "UObject/Class.h"
#include "UObject/EnumProperty.h"
#include "UObject/Object.h"
#include "UObject/PropertyPortFlags.h"
#include "UObject/StrProperty.h"
#include "UObject/TextProperty.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UnrealType.h"

DEFINE_LOG_CATEGORY_STATIC(LogAgentGame, Log, All);

namespace AgentGame
{
	namespace
	{
		TMap<TWeakObjectPtr<APlayerController>, TSet<FKey>> GPressedKeys;
		TWeakObjectPtr<UWorld> GPressedKeysWorld;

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

		/**
		 * 当前正在运行的游戏世界：优先 PIE（编辑器里可能还有编辑器世界 / 多个 PIE 客户端世界），
		 * 其次独立运行的游戏世界（-game / 打包游戏）。不依赖 GEditor。
		 */
		UWorld* FindGameWorld()
		{
			if (GEngine == nullptr)
			{
				return nullptr;
			}
			for (const FWorldContext& Context : GEngine->GetWorldContexts())
			{
				if (Context.WorldType == EWorldType::PIE && Context.World() != nullptr)
				{
					return Context.World();
				}
			}
			for (const FWorldContext& Context : GEngine->GetWorldContexts())
			{
				if (Context.WorldType == EWorldType::Game && Context.World() != nullptr)
				{
					return Context.World();
				}
			}
			return nullptr;
		}

		UWorld* RequireGameWorld(FString& OutError)
		{
			UWorld* World = FindGameWorld();
			if (World == nullptr)
			{
				OutError = TEXT("当前没有正在运行的游戏世界（PIE 或独立运行的游戏）；编辑器里先调用 pie_start 并等待 pie_state.ready=true。");
			}
			return World;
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

		/** Project module names from the .uproject, used as the script path fallback. */
		const TArray<FString>& ProjectScriptModules()
		{
			static TArray<FString> Modules;
			static bool bLoaded = false;
			if (!bLoaded)
			{
				bLoaded = true;
				const FString ProjectFile = FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath());
				FString Text;
				if (!ProjectFile.IsEmpty() && FFileHelper::LoadFileToString(Text, *ProjectFile))
				{
					TSharedPtr<FJsonObject> Root;
					const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Text);
					if (FJsonSerializer::Deserialize(Reader, Root) && Root.IsValid())
					{
						const TArray<TSharedPtr<FJsonValue>>* ModuleValues = nullptr;
						if (Root->TryGetArrayField(TEXT("Modules"), ModuleValues) && ModuleValues)
						{
							for (const TSharedPtr<FJsonValue>& Value : *ModuleValues)
							{
								const TSharedPtr<FJsonObject>* Module = nullptr;
								if (Value.IsValid() && Value->TryGetObject(Module) && Module && Module->IsValid())
								{
									FString Name;
									if ((*Module)->TryGetStringField(TEXT("Name"), Name) && !Name.IsEmpty())
									{
										Modules.AddUnique(Name);
									}
								}
							}
						}
					}
				}
			}
			return Modules;
		}

		UClass* FindClassByName(const FString& InName)
		{
			if (InName.IsEmpty())
			{
				return nullptr;
			}
			if (InName.StartsWith(TEXT("/")))
			{
				if (UClass* Found = FindObject<UClass>(nullptr, *InName))
				{
					return Found;
				}
				return LoadObject<UClass>(nullptr, *InName);
			}

			TArray<FString> Candidates;
			Candidates.Add(InName);
			Candidates.Add(FString::Printf(TEXT("U%s"), *InName));
			Candidates.Add(FString::Printf(TEXT("A%s"), *InName));
			if (InName.Len() > 1 && (InName[0] == TEXT('U') || InName[0] == TEXT('A')))
			{
				Candidates.Add(InName.RightChop(1));
			}
			for (const FString& Candidate : Candidates)
			{
				if (UClass* Found = Cast<UClass>(StaticFindFirstObject(
					UClass::StaticClass(), *Candidate, EFindFirstObjectOptions::NativeFirst)))
				{
					return Found;
				}
			}
			// Script classes may live in modules that are not loaded yet. Resolve the
			// module names from the project instead of hardcoding any game module.
			for (const FString& ModuleName : ProjectScriptModules())
			{
				for (const FString& Candidate : Candidates)
				{
					if (UClass* Found = LoadObject<UClass>(
						nullptr, *FString::Printf(TEXT("/Script/%s.%s"), *ModuleName, *Candidate)))
					{
						return Found;
					}
				}
			}
			return nullptr;
		}

		bool ClassHierarchyContains(const UClass* Class, const FString& Needle)
		{
			for (const UClass* Current = Class; Current != nullptr; Current = Current->GetSuperClass())
			{
				if (Current->GetName().Equals(Needle, ESearchCase::IgnoreCase)
					|| Current->GetName().Contains(Needle, ESearchCase::IgnoreCase))
				{
					return true;
				}
			}
			return false;
		}

		AActor* ResolveActor(UWorld* World, const FString& ActorId, FString& OutError)
		{
			if (ActorId.IsEmpty())
			{
				OutError = TEXT("缺少 actor / id 参数（可用 game_actors 返回的 id、Actor 名或 label）");
				return nullptr;
			}
			TArray<AActor*> Matches;
			const FString Needle = ActorId.TrimStartAndEnd();
			const bool bPathLike = Needle.Contains(TEXT(".")) || Needle.Contains(TEXT(":"));
			for (TActorIterator<AActor> It(World); It; ++It)
			{
				AActor* Actor = *It;
				if (!IsValid(Actor))
				{
					continue;
				}
				const FString Path = Actor->GetPathName();
				bool bMatch = Path.Equals(Needle, ESearchCase::IgnoreCase)
					|| Actor->GetName().Equals(Needle, ESearchCase::IgnoreCase);
				if (!bMatch && bPathLike)
				{
					// 接受完整对象路径，或省略包名的后缀（例如 PersistentLevel.BP_BreakableCrate_C_0）。
					// 注意不能对 Actor 路径做“剥包名”归一化：所有 Actor 会得到同一个包名而全部误命中。
					bMatch = Path.EndsWith(Needle, ESearchCase::IgnoreCase)
						|| Path.EndsWith(FString(TEXT(":")) + Needle, ESearchCase::IgnoreCase)
						|| Path.EndsWith(FString(TEXT(".")) + Needle, ESearchCase::IgnoreCase);
				}
#if WITH_EDITOR
				if (!bMatch && Actor->GetActorLabel().Equals(Needle, ESearchCase::IgnoreCase))
				{
					bMatch = true;
				}
#endif
				if (bMatch)
				{
					Matches.Add(Actor);
				}
			}

			if (Matches.Num() == 1)
			{
				return Matches[0];
			}
			if (Matches.Num() > 1)
			{
				FString Names;
				for (int32 Index = 0; Index < Matches.Num() && Index < 8; ++Index)
				{
					Names += (Index > 0 ? TEXT(", ") : TEXT("")) + Matches[Index]->GetPathName();
				}
				OutError = FString::Printf(TEXT("actor 标识 [%s] 匹配到 %d 个 Actor，请用完整 id：%s"),
					*Needle, Matches.Num(), *Names);
				return nullptr;
			}
			OutError = FString::Printf(TEXT("在 PIE 世界里找不到 Actor [%s]；可先用 game_actors 列出。"), *Needle);
			return nullptr;
		}

		TSharedPtr<FJsonValue> PropertyToJsonValue(
			FProperty* Prop,
			const void* ValuePtr,
			UObject* Owner,
			int32 Depth = 0,
			int32 MaxDepth = 3)
		{
			if (Prop == nullptr || ValuePtr == nullptr)
			{
				return MakeShared<FJsonValueNull>();
			}

			if (FBoolProperty* P = CastField<FBoolProperty>(Prop))
			{
				return MakeShared<FJsonValueBoolean>(P->GetPropertyValue(ValuePtr));
			}
			if (FEnumProperty* P = CastField<FEnumProperty>(Prop))
			{
				const int64 Raw = P->GetUnderlyingProperty()->GetSignedIntPropertyValue(ValuePtr);
				const UEnum* Enum = P->GetEnum();
				return MakeShared<FJsonValueString>(Enum ? Enum->GetNameStringByValue(Raw) : FString::FromInt(static_cast<int32>(Raw)));
			}
			if (FByteProperty* P = CastField<FByteProperty>(Prop))
			{
				const uint8 Raw = FByteProperty::GetPropertyValue(ValuePtr);
				if (P->Enum)
				{
					return MakeShared<FJsonValueString>(P->Enum->GetNameStringByValue(Raw));
				}
				return MakeShared<FJsonValueNumber>(Raw);
			}
			if (FInt8Property* P = CastField<FInt8Property>(Prop))
			{
				return MakeShared<FJsonValueNumber>(FInt8Property::GetPropertyValue(ValuePtr));
			}
			if (FInt16Property* P = CastField<FInt16Property>(Prop))
			{
				return MakeShared<FJsonValueNumber>(FInt16Property::GetPropertyValue(ValuePtr));
			}
			if (FIntProperty* P = CastField<FIntProperty>(Prop))
			{
				return MakeShared<FJsonValueNumber>(FIntProperty::GetPropertyValue(ValuePtr));
			}
			if (FInt64Property* P = CastField<FInt64Property>(Prop))
			{
				return MakeShared<FJsonValueNumber>(static_cast<double>(FInt64Property::GetPropertyValue(ValuePtr)));
			}
			if (FUInt16Property* P = CastField<FUInt16Property>(Prop))
			{
				return MakeShared<FJsonValueNumber>(FUInt16Property::GetPropertyValue(ValuePtr));
			}
			if (FUInt32Property* P = CastField<FUInt32Property>(Prop))
			{
				return MakeShared<FJsonValueNumber>(FUInt32Property::GetPropertyValue(ValuePtr));
			}
			if (FUInt64Property* P = CastField<FUInt64Property>(Prop))
			{
				return MakeShared<FJsonValueNumber>(static_cast<double>(FUInt64Property::GetPropertyValue(ValuePtr)));
			}
			if (FFloatProperty* P = CastField<FFloatProperty>(Prop))
			{
				return MakeShared<FJsonValueNumber>(FFloatProperty::GetPropertyValue(ValuePtr));
			}
			if (FDoubleProperty* P = CastField<FDoubleProperty>(Prop))
			{
				return MakeShared<FJsonValueNumber>(FDoubleProperty::GetPropertyValue(ValuePtr));
			}
			if (FStrProperty* P = CastField<FStrProperty>(Prop))
			{
				return MakeShared<FJsonValueString>(FStrProperty::GetPropertyValue(ValuePtr));
			}
			if (FNameProperty* P = CastField<FNameProperty>(Prop))
			{
				return MakeShared<FJsonValueString>(FNameProperty::GetPropertyValue(ValuePtr).ToString());
			}
			if (FSoftObjectProperty* P = CastField<FSoftObjectProperty>(Prop))
			{
				return MakeShared<FJsonValueString>(
					FSoftObjectProperty::GetPropertyValue(ValuePtr).ToSoftObjectPath().ToString());
			}
			if (FObjectPropertyBase* P = CastField<FObjectPropertyBase>(Prop))
			{
				UObject* Object = P->GetObjectPropertyValue(ValuePtr);
				return MakeShared<FJsonValueString>(Object ? Object->GetPathName() : FString());
			}
			if (FStructProperty* P = CastField<FStructProperty>(Prop))
			{
				if (P->Struct == FInstancedStruct::StaticStruct())
				{
					const FInstancedStruct& Instanced = *static_cast<const FInstancedStruct*>(ValuePtr);
					const UScriptStruct* ScriptStruct = Instanced.GetScriptStruct();
					const uint8* Memory = Instanced.GetMemory();
					if (ScriptStruct == nullptr || Memory == nullptr)
					{
						return MakeShared<FJsonValueNull>();
					}
					TSharedPtr<FJsonObject> InstancedObj = MakeShared<FJsonObject>();
					InstancedObj->SetStringField(TEXT("__struct"), ScriptStruct->GetName());
					if (Depth < MaxDepth)
					{
						int32 FieldCount = 0;
						for (TFieldIterator<FProperty> It(ScriptStruct, EFieldIteratorFlags::IncludeSuper); It; ++It)
						{
							FProperty* Field = *It;
							if (Field == nullptr
								|| Field->HasAnyPropertyFlags(CPF_Parm | CPF_ReturnParm | CPF_Deprecated))
							{
								continue;
							}
							if (FieldCount++ >= 128)
							{
								break;
							}
							const void* FieldPtr = Field->ContainerPtrToValuePtr<void>(Memory);
							InstancedObj->SetField(
								Field->GetName(),
								PropertyToJsonValue(Field, FieldPtr, Owner, Depth + 1, MaxDepth));
						}
					}
					return MakeShared<FJsonValueObject>(InstancedObj);
				}
				if (P->Struct == TBaseStructure<FVector>::Get())
				{
					return MakeShared<FJsonValueObject>(VectorToJson(*static_cast<const FVector*>(ValuePtr)));
				}
				if (P->Struct == TBaseStructure<FVector2D>::Get())
				{
					const FVector2D& Value = *static_cast<const FVector2D*>(ValuePtr);
					TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
					Obj->SetNumberField(TEXT("x"), Value.X);
					Obj->SetNumberField(TEXT("y"), Value.Y);
					return MakeShared<FJsonValueObject>(Obj);
				}
				if (P->Struct == TBaseStructure<FRotator>::Get())
				{
					return MakeShared<FJsonValueObject>(RotatorToJson(*static_cast<const FRotator*>(ValuePtr)));
				}
				if (P->Struct == TBaseStructure<FLinearColor>::Get())
				{
					const FLinearColor& Value = *static_cast<const FLinearColor*>(ValuePtr);
					TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
					Obj->SetNumberField(TEXT("r"), Value.R);
					Obj->SetNumberField(TEXT("g"), Value.G);
					Obj->SetNumberField(TEXT("b"), Value.B);
					Obj->SetNumberField(TEXT("a"), Value.A);
					return MakeShared<FJsonValueObject>(Obj);
				}
				if (P->Struct != nullptr && Depth < MaxDepth)
				{
					TSharedPtr<FJsonObject> StructObj = MakeShared<FJsonObject>();
					int32 FieldCount = 0;
					for (TFieldIterator<FProperty> It(P->Struct, EFieldIteratorFlags::IncludeSuper); It; ++It)
					{
						FProperty* Field = *It;
						if (Field == nullptr
							|| Field->HasAnyPropertyFlags(CPF_Parm | CPF_ReturnParm | CPF_Deprecated))
						{
							continue;
						}
						if (FieldCount++ >= 128)
						{
							break;
						}
						const void* FieldPtr = Field->ContainerPtrToValuePtr<void>(ValuePtr);
						StructObj->SetField(
							Field->GetName(),
							PropertyToJsonValue(Field, FieldPtr, Owner, Depth + 1, MaxDepth));
					}
					return MakeShared<FJsonValueObject>(StructObj);
				}
			}
			if (FArrayProperty* P = CastField<FArrayProperty>(Prop))
			{
				FScriptArrayHelper Helper(P, ValuePtr);
				TArray<TSharedPtr<FJsonValue>> Items;
				const int32 MaxItems = 512;
				for (int32 Index = 0; Index < Helper.Num() && Index < MaxItems; ++Index)
				{
					Items.Add(PropertyToJsonValue(P->Inner, Helper.GetElementPtr(Index), Owner, Depth + 1, MaxDepth));
				}
				return MakeShared<FJsonValueArray>(Items);
			}
			if (FMapProperty* P = CastField<FMapProperty>(Prop))
			{
				FScriptMapHelper Helper(P, ValuePtr);
				TArray<TSharedPtr<FJsonValue>> Pairs;
				const int32 MaxItems = 512;
				for (int32 Index = 0; Index < Helper.GetMaxIndex() && Pairs.Num() < MaxItems; ++Index)
				{
					if (!Helper.IsValidIndex(Index))
					{
						continue;
					}
					TSharedPtr<FJsonObject> Pair = MakeShared<FJsonObject>();
					Pair->SetField(
						TEXT("key"),
						PropertyToJsonValue(P->KeyProp, Helper.GetKeyPtr(Index), Owner, Depth + 1, MaxDepth));
					Pair->SetField(
						TEXT("value"),
						PropertyToJsonValue(P->ValueProp, Helper.GetValuePtr(Index), Owner, Depth + 1, MaxDepth));
					Pairs.Add(MakeShared<FJsonValueObject>(Pair));
				}
				return MakeShared<FJsonValueArray>(Pairs);
			}
			if (FSetProperty* P = CastField<FSetProperty>(Prop))
			{
				FScriptSetHelper Helper(P, ValuePtr);
				TArray<TSharedPtr<FJsonValue>> Items;
				const int32 MaxItems = 512;
				for (int32 Index = 0; Index < Helper.GetMaxIndex() && Items.Num() < MaxItems; ++Index)
				{
					if (!Helper.IsValidIndex(Index))
					{
						continue;
					}
					Items.Add(PropertyToJsonValue(
						P->ElementProp, Helper.GetElementPtr(Index), Owner, Depth + 1, MaxDepth));
				}
				return MakeShared<FJsonValueArray>(Items);
			}

			FString Text;
			Prop->ExportTextItem_Direct(Text, ValuePtr, nullptr, Owner, PPF_None);
			return MakeShared<FJsonValueString>(Text);
		}

		void FillActorJson(
			AActor* Actor,
			const TArray<FString>& RequestedProps,
			TSharedPtr<FJsonObject>& Out,
			int32 MaxPropertyDepth = 3)
		{
			Out->SetStringField(TEXT("id"), Actor->GetPathName());
			Out->SetStringField(TEXT("name"), Actor->GetName());
			Out->SetStringField(TEXT("class"), Actor->GetClass()->GetName());
			Out->SetStringField(TEXT("classPath"), Actor->GetClass()->GetPathName());
			Out->SetObjectField(TEXT("location"), VectorToJson(Actor->GetActorLocation()));
			Out->SetObjectField(TEXT("rotation"), RotatorToJson(Actor->GetActorRotation()));
			Out->SetObjectField(TEXT("velocity"), VectorToJson(Actor->GetVelocity()));
			FVector BoundsOrigin = FVector::ZeroVector;
			FVector BoundsExtent = FVector::ZeroVector;
			Actor->GetActorBounds(false, BoundsOrigin, BoundsExtent);
			TSharedPtr<FJsonObject> Bounds = MakeShared<FJsonObject>();
			Bounds->SetObjectField(TEXT("origin"), VectorToJson(BoundsOrigin));
			Bounds->SetObjectField(TEXT("extent"), VectorToJson(BoundsExtent));
			Out->SetObjectField(TEXT("bounds"), Bounds);
			Out->SetNumberField(TEXT("lifespan"), Actor->GetLifeSpan());
			Out->SetNumberField(TEXT("initialLifespan"), Actor->InitialLifeSpan);
			Out->SetBoolField(TEXT("dying"), Actor->IsActorBeingDestroyed());
#if WITH_EDITOR
			Out->SetStringField(TEXT("label"), Actor->GetActorLabel());
#endif
			if (AActor* Owner = Actor->GetOwner())
			{
				Out->SetStringField(TEXT("owner"), Owner->GetPathName());
			}
			TArray<TSharedPtr<FJsonValue>> Tags;
			for (const FName& Tag : Actor->Tags)
			{
				Tags.Add(MakeShared<FJsonValueString>(Tag.ToString()));
			}
			Out->SetArrayField(TEXT("tags"), Tags);

			if (RequestedProps.Num() > 0)
			{
				TSharedPtr<FJsonObject> Props = MakeShared<FJsonObject>();
				TArray<TSharedPtr<FJsonValue>> Missing;
				for (const FString& PropertyName : RequestedProps)
				{
					FProperty* Prop = Actor->GetClass()->FindPropertyByName(FName(*PropertyName));
					if (Prop == nullptr)
					{
						Missing.Add(MakeShared<FJsonValueString>(PropertyName));
						Props->SetField(PropertyName, MakeShared<FJsonValueNull>());
						continue;
					}
					const void* ValuePtr = Prop->ContainerPtrToValuePtr<void>(Actor);
					Props->SetField(
						PropertyName,
						PropertyToJsonValue(Prop, ValuePtr, Actor, 0, MaxPropertyDepth));
				}
				Out->SetObjectField(TEXT("properties"), Props);
				if (Missing.Num() > 0)
				{
					Out->SetArrayField(TEXT("missingProperties"), Missing);
				}
			}
		}

		void FillReflectedProperties(
			UObject* Object,
			const TArray<FString>& RequestedProps,
			int32 MaxDepth,
			bool bIncludeAllWhenEmpty,
			TSharedPtr<FJsonObject>& OutProps,
			TArray<FString>& OutMissing)
		{
			if (Object == nullptr)
			{
				return;
			}
			if (RequestedProps.Num() > 0)
			{
				for (const FString& PropertyName : RequestedProps)
				{
					FProperty* Prop = Object->GetClass()->FindPropertyByName(FName(*PropertyName));
					if (Prop == nullptr)
					{
						OutMissing.Add(PropertyName);
						OutProps->SetField(PropertyName, MakeShared<FJsonValueNull>());
						continue;
					}
					const void* ValuePtr = Prop->ContainerPtrToValuePtr<void>(Object);
					OutProps->SetField(
						PropertyName,
						PropertyToJsonValue(Prop, ValuePtr, Object, 0, MaxDepth));
				}
				return;
			}
			if (!bIncludeAllWhenEmpty)
			{
				return;
			}

			int32 FieldCount = 0;
			for (TFieldIterator<FProperty> It(Object->GetClass(), EFieldIteratorFlags::IncludeSuper); It; ++It)
			{
				FProperty* Prop = *It;
				if (Prop == nullptr
					|| Prop->HasAnyPropertyFlags(CPF_Parm | CPF_ReturnParm | CPF_Deprecated))
				{
					continue;
				}
				if (FieldCount++ >= 256)
				{
					break;
				}
				const void* ValuePtr = Prop->ContainerPtrToValuePtr<void>(Object);
				OutProps->SetField(
					Prop->GetName(),
					PropertyToJsonValue(Prop, ValuePtr, Object, 0, MaxDepth));
			}
		}

		TArray<FString> GetStringArrayArg(const TSharedPtr<FJsonObject>& Args, const TCHAR* Field)
		{
			TArray<FString> Result;
			const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
			if (Args.IsValid() && Args->TryGetArrayField(FString(Field), Values) && Values)
			{
				for (const TSharedPtr<FJsonValue>& Value : *Values)
				{
					FString Text;
					if (Value.IsValid() && Value->TryGetString(Text) && !Text.IsEmpty())
					{
						Result.Add(Text);
					}
				}
			}
			return Result;
		}

		FKey ResolveKey(const FString& InName)
		{
			FString Name = InName;
			if (Name.Equals(TEXT("LMB"), ESearchCase::IgnoreCase))
			{
				Name = TEXT("LeftMouseButton");
			}
			else if (Name.Equals(TEXT("RMB"), ESearchCase::IgnoreCase))
			{
				Name = TEXT("RightMouseButton");
			}
			else if (Name.Equals(TEXT("MMB"), ESearchCase::IgnoreCase))
			{
				Name = TEXT("MiddleMouseButton");
			}
			else if (Name.Equals(TEXT("Space"), ESearchCase::IgnoreCase))
			{
				Name = TEXT("SpaceBar");
			}
			else if (Name.Equals(TEXT("Shift"), ESearchCase::IgnoreCase))
			{
				Name = TEXT("LeftShift");
			}
			else if (Name.Equals(TEXT("Ctrl"), ESearchCase::IgnoreCase))
			{
				Name = TEXT("LeftControl");
			}
			else if (Name.Equals(TEXT("Alt"), ESearchCase::IgnoreCase))
			{
				Name = TEXT("LeftAlt");
			}
			else if (Name.Equals(TEXT("Esc"), ESearchCase::IgnoreCase))
			{
				Name = TEXT("Escape");
			}
			const FKey Key = FKey(FName(*Name));
			if (Key.IsValid())
			{
				return Key;
			}
			if (Name.Len() == 1)
			{
				return FKey(FName(*FString::Chr(FChar::ToUpper(Name[0]))));
			}
			return FKey();
		}

		APlayerController* ResolvePlayerController(UWorld* World, const TSharedPtr<FJsonObject>& Args)
		{
			const int32 PlayerIndex = FMath::Max(0, GetIntArg(Args, TEXT("player"), 0));
			if (APlayerController* Controller = UGameplayStatics::GetPlayerController(World, PlayerIndex))
			{
				return Controller;
			}
			return World ? World->GetFirstPlayerController() : nullptr;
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

		bool SolveAimRotation(
			APlayerController* Controller,
			const FVector& TargetLocation,
			FRotator& OutDesired,
			FString& OutSolver,
			double& OutResidualCm)
		{
			OutSolver = TEXT("fallback_closest_point");
			OutResidualCm = -1.0;
			APawn* Pawn = Controller ? Controller->GetPawn() : nullptr;
			FVector ViewLocation;
			FRotator ViewRotation;
			GetControllerViewPoint(Controller, ViewLocation, ViewRotation);
			if (Pawn != nullptr)
			{
				// Optional third-person offset-curve camera (configured per project):
				//   Camera = Pivot + Rotation.RotateVector(Curve.Eval(Pitch))
				// Solving against the real curve avoids the positive feedback of iterating
				// from the current camera position; without a configured curve the generic
				// direct_view_fallback below is used.
				const FString CurvePath = ConfiguredCameraOffsetCurve();
				UCurveVector* OffsetCurve = CurvePath.IsEmpty()
					? nullptr
					: LoadObject<UCurveVector>(nullptr, *CurvePath);
				if (OffsetCurve != nullptr)
				{
					const FVector PivotLocation = GetCameraPivotLocation(Pawn);

					const FVector D = TargetLocation - PivotLocation;
					const double HorizontalRadius = FMath::Sqrt(D.X * D.X + D.Y * D.Y);
					const double CurrentYaw = FRotator::NormalizeAxis(Controller->GetControlRotation().Yaw);
					double Pitch = FMath::Clamp(
						FMath::RadiansToDegrees(FMath::Atan2(D.Z, HorizontalRadius)), -80.0, 80.0);
					double Yaw = CurrentYaw;
					bool bSolved = true;
					for (int32 Iteration = 0; Iteration < 10; ++Iteration)
					{
						const FVector Offset = OffsetCurve->GetVectorValue(Pitch);
						const double LateralOffset = Offset.Y;
						const double RadiusForYaw = FMath::Sqrt(D.X * D.X + D.Y * D.Y);
						if (RadiusForYaw <= FMath::Abs(LateralOffset) + KINDA_SMALL_NUMBER)
						{
							bSolved = false;
							break;
						}
						const double Phase = FMath::RadiansToDegrees(FMath::Atan2(-D.X, D.Y));
						const double Spread = FMath::RadiansToDegrees(
							FMath::Acos(FMath::Clamp(LateralOffset / RadiusForYaw, -1.0, 1.0)));
						const double CandidateA = Phase + Spread;
						const double CandidateB = Phase - Spread;
						const auto ForwardDot = [&D](double InYaw)
						{
							const double YawRad = FMath::DegreesToRadians(InYaw);
							return D.X * FMath::Cos(YawRad) + D.Y * FMath::Sin(YawRad);
						};
						double NewYaw = CandidateA;
						const bool bAForward = ForwardDot(CandidateA) > 0.0;
						const bool bBForward = ForwardDot(CandidateB) > 0.0;
						if (bAForward != bBForward)
						{
							NewYaw = bAForward ? CandidateA : CandidateB;
						}
						else
						{
							const double ErrorA = FMath::Abs(FMath::FindDeltaAngleDegrees(CurrentYaw, CandidateA));
							const double ErrorB = FMath::Abs(FMath::FindDeltaAngleDegrees(CurrentYaw, CandidateB));
							NewYaw = ErrorA <= ErrorB ? CandidateA : CandidateB;
						}
						Yaw = NewYaw;
						const double YawRad = FMath::DegreesToRadians(Yaw);
						const double ForwardPlanar = D.X * FMath::Cos(YawRad) + D.Y * FMath::Sin(YawRad);

						const auto PitchEquation = [&](double InPitch)
						{
							const FVector CurveOffset = OffsetCurve->GetVectorValue(InPitch);
							const double P = FMath::DegreesToRadians(InPitch);
							return -ForwardPlanar * FMath::Sin(P) + D.Z * FMath::Cos(P) - CurveOffset.Z;
						};
						double NewPitch = Pitch;
						double BestAbs = TNumericLimits<double>::Max();
						for (int32 Step = -80; Step < 80; ++Step)
						{
							const double P0 = static_cast<double>(Step);
							const double P1 = static_cast<double>(Step + 1);
							const double G0 = PitchEquation(P0);
							const double G1 = PitchEquation(P1);
							if (FMath::Abs(G0) < BestAbs)
							{
								BestAbs = FMath::Abs(G0);
								NewPitch = P0;
							}
							if (G0 == 0.0 || G0 * G1 > 0.0)
							{
								continue;
							}
							double Lo = P0;
							double Hi = P1;
							for (int32 Bisect = 0; Bisect < 18; ++Bisect)
							{
								const double Mid = 0.5 * (Lo + Hi);
								if (PitchEquation(Lo) * PitchEquation(Mid) <= 0.0)
								{
									Hi = Mid;
								}
								else
								{
									Lo = Mid;
								}
							}
							const double Root = 0.5 * (Lo + Hi);
							const double PRad = FMath::DegreesToRadians(Root);
							const double ForwardDistance = ForwardPlanar * FMath::Cos(PRad) + D.Z * FMath::Sin(PRad);
							if (ForwardDistance > 0.0)
							{
								NewPitch = Root;
								break;
							}
						}
						if (FMath::Abs(NewPitch - Pitch) < 0.01 && Iteration > 0)
						{
							Pitch = NewPitch;
							break;
						}
						Pitch = FMath::Clamp(NewPitch, -80.0, 80.0);
					}

					if (bSolved)
					{
						OutDesired = FRotator(
							FMath::Clamp(Pitch, -80.0, 80.0),
							FRotator::NormalizeAxis(static_cast<float>(Yaw)),
							0.0f);
						const FVector PredictedCamera = PivotLocation
							+ OutDesired.RotateVector(OffsetCurve->GetVectorValue(OutDesired.Pitch));
						const FVector Forward = OutDesired.Vector();
						const double AlongRay = FVector::DotProduct(TargetLocation - PredictedCamera, Forward);
						const FVector Closest = PredictedCamera + Forward * AlongRay;
						if (!OutDesired.ContainsNaN() && FVector::DistSquared(Closest, TargetLocation) < 25.0)
						{
							OutResidualCm = FVector::Dist(Closest, TargetLocation);
							OutSolver = TEXT("camera_curve");
							return true;
						}
						OutResidualCm = FVector::Dist(Closest, TargetLocation);
						OutSolver = FString::Printf(TEXT("camera_curve_rejected(residual=%.2fcm)->fallback"), OutResidualCm);
					}
				}

				// 通用回退：直接朝向当前相机到目标的向量。
				// 旧实现把“当前视线在玩家处的点”当参考，会与第三人称相机偏移曲线形成正反馈，
				// 在目标较近时越转越偏；直接向量配合调用方的逐次输入收敛更稳定。
				OutSolver = TEXT("direct_view_fallback");
				OutDesired = (TargetLocation - ViewLocation).Rotation();
				OutDesired.Pitch = FMath::Clamp(OutDesired.Pitch, -80.0f, 80.0f);
				OutDesired.Roll = 0.0f;
				return !OutDesired.ContainsNaN();
			}

			OutDesired = (TargetLocation - ViewLocation).Rotation();
			OutDesired.Pitch = FMath::Clamp(OutDesired.Pitch, -80.0f, 80.0f);
			OutDesired.Roll = 0.0f;
			return !OutDesired.ContainsNaN();
		}

		bool SendKeyEvent(APlayerController* Controller, const FKey& Key, EInputEvent Event)
		{
			if (!IsValid(Controller) || !Key.IsValid())
			{
				return false;
			}
			FViewport* Viewport = nullptr;
			if (UWorld* World = Controller->GetWorld())
			{
				if (UGameViewportClient* Client = World->GetGameViewport())
				{
					Viewport = Client->Viewport;
				}
			}
			if (Viewport == nullptr && GEngine != nullptr && GEngine->GameViewport != nullptr)
			{
				Viewport = GEngine->GameViewport->Viewport;
			}
			const FInputDeviceId DeviceId = IPlatformInputDeviceMapper::Get().GetPrimaryInputDeviceForUser(Controller->GetPlatformUserId());
			FInputKeyEventArgs EventArgs(
				Viewport,
				DeviceId,
				Key,
				Event,
				Event == IE_Pressed ? 1.0f : 0.0f,
				false,
				FPlatformTime::Cycles64());
			return Controller->InputKey(EventArgs);
		}

		void ResetPressedKeysIfWorldChanged(UWorld* World)
		{
			if (GPressedKeysWorld.Get() != World)
			{
				GPressedKeys.Reset();
				GPressedKeysWorld = World;
			}
		}

		bool InvokeStringFunction(UObject* Target, const FString& FunctionName, FString& OutJson, FString& OutError)
		{
			if (!IsValid(Target))
			{
				OutError = TEXT("目标对象无效");
				return false;
			}
			UFunction* Function = Target->FindFunction(FName(*FunctionName));
			if (Function == nullptr)
			{
				OutError = FString::Printf(TEXT("%s 上找不到 UFUNCTION %s"),
					*Target->GetPathName(), *FunctionName);
				return false;
			}
			FStrProperty* ReturnProp = CastField<FStrProperty>(Function->GetReturnProperty());
			if (ReturnProp == nullptr)
			{
				OutError = FString::Printf(TEXT("UFUNCTION %s 的返回值不是 FString（当前只支持返回 JSON 字符串的调试入口）"),
					*FunctionName);
				return false;
			}
			const int32 BufferSize = FMath::Max(
				static_cast<int32>(Function->ParmsSize),
				ReturnProp->GetOffset_ForUFunction() + ReturnProp->GetSize());
			uint8* Buffer = static_cast<uint8*>(FMemory_Alloca(FMath::Max(BufferSize, 8)));
			FMemory::Memzero(Buffer, FMath::Max(BufferSize, 8));
			Target->ProcessEvent(Function, Buffer);
			const FString* Value = ReturnProp->ContainerPtrToValuePtr<FString>(Buffer);
			OutJson = Value ? *Value : FString();
			return true;
		}

		bool ParseJsonObject(const FString& Text, TSharedPtr<FJsonObject>& OutObject)
		{
			TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Text);
			return FJsonSerializer::Deserialize(Reader, OutObject) && OutObject.IsValid();
		}

		UObject* FindWorldSubsystemObject(UWorld* World, UClass* Class)
		{
			for (TObjectIterator<UObject> It; It; ++It)
			{
				UObject* Object = *It;
				if (!IsValid(Object) || Object->IsTemplate() || !Object->IsA(Class))
				{
					continue;
				}
				if (Object->GetWorld() == World)
				{
					return Object;
				}
			}
			return nullptr;
		}

		bool RunGameInputAction(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			UWorld* World = RequireGameWorld(OutError);
			if (World == nullptr)
			{
				return false;
			}
			APlayerController* Controller = ResolvePlayerController(World, Args);
			if (Controller == nullptr)
			{
				OutError = TEXT("PIE 世界里没有 PlayerController（可能玩家还没 spawn，或体验仍在加载）。");
				return false;
			}
			ResetPressedKeysIfWorldChanged(World);

			const FString Action = GetStringArg(Args, TEXT("action"));
			OutData->SetStringField(TEXT("action"), Action);
			OutData->SetStringField(TEXT("controller"), Controller->GetPathName());

			if (Action == TEXT("teleport"))
			{
				APawn* Pawn = Controller->GetPawn();
				if (Pawn == nullptr)
				{
					OutError = TEXT("PIE 玩家还没有 Pawn，无法定位。");
					return false;
				}
				FVector TargetLocation;
				if (!ParseVectorField(Args, TEXT("location"), TargetLocation))
				{
					OutError = TEXT("teleport 需要 location（{x,y,z} / [x,y,z]）");
					return false;
				}
				FRotator TargetRotation = Controller->GetControlRotation();
				const bool bHasRotation = ParseRotatorField(Args, TEXT("rotation"), TargetRotation);
				const FVector BeforeLocation = Pawn->GetActorLocation();
				const FRotator BeforeRotation = Pawn->GetActorRotation();
				const bool bMoved = Pawn->SetActorLocationAndRotation(
					TargetLocation, TargetRotation, false, nullptr, ETeleportType::TeleportPhysics);
				Controller->SetControlRotation(TargetRotation);
				OutData->SetObjectField(TEXT("beforeLocation"), VectorToJson(BeforeLocation));
				OutData->SetObjectField(TEXT("beforeRotation"), RotatorToJson(BeforeRotation));
				OutData->SetObjectField(TEXT("location"), VectorToJson(Pawn->GetActorLocation()));
				OutData->SetObjectField(TEXT("rotation"), RotatorToJson(Pawn->GetActorRotation()));
				OutData->SetBoolField(TEXT("moved"), bMoved);
				OutData->SetBoolField(TEXT("rotationApplied"), bHasRotation);
				AgentOverlay::NotifyGameAction(TEXT("teleport"));
				return true;
			}

			if (Action == TEXT("key_down") || Action == TEXT("key_up") || Action == TEXT("tap") || Action == TEXT("hold"))
			{
				const FKey Key = ResolveKey(GetStringArg(Args, TEXT("key")));
				if (!Key.IsValid())
				{
					OutError = FString::Printf(TEXT("未知按键名: %s（可用 FKey 名，如 W / E / SpaceBar / LeftMouseButton）"),
						*GetStringArg(Args, TEXT("key")));
					return false;
				}
				OutData->SetStringField(TEXT("key"), Key.ToString());

				const bool bPress = Action == TEXT("key_down") || Action == TEXT("tap") || Action == TEXT("hold");
				const bool bRelease = Action == TEXT("key_up");
				bool bSent = true;
				if (bPress)
				{
					bSent = SendKeyEvent(Controller, Key, IE_Pressed) && bSent;
					GPressedKeys.FindOrAdd(Controller).Add(Key);
				}
				if (bRelease)
				{
					bSent = SendKeyEvent(Controller, Key, IE_Released) && bSent;
					if (TSet<FKey>* Keys = GPressedKeys.Find(Controller))
					{
						Keys->Remove(Key);
					}
				}
				if (Action == TEXT("tap") || Action == TEXT("hold"))
				{
					double DurationMs = 80.0;
					if (!GetNumberArg(Args, TEXT("duration_ms"), DurationMs))
					{
						DurationMs = 80.0;
					}
					DurationMs = FMath::Clamp(DurationMs, 10.0, 60000.0);
					const float DelaySeconds = static_cast<float>(DurationMs / 1000.0);
					TWeakObjectPtr<APlayerController> WeakController(Controller);
					TWeakObjectPtr<UWorld> WeakWorld(World);
					FTimerHandle Handle;
					World->GetTimerManager().SetTimer(Handle, FTimerDelegate::CreateWeakLambda(Controller,
						[WeakController, WeakWorld, Key, DelaySeconds]()
						{
							if (APlayerController* PC = WeakController.Get())
							{
								SendKeyEvent(PC, Key, IE_Released);
								if (TSet<FKey>* Keys = GPressedKeys.Find(PC))
								{
									Keys->Remove(Key);
								}
							}
							AgentOverlay::NotifyGameKeyUp(Key.ToString());
						}), DelaySeconds, false);
					OutData->SetNumberField(TEXT("duration_ms"), DurationMs);
				}
				if (bSent)
				{
					if (Action == TEXT("tap") || Action == TEXT("hold"))
					{
						double NotifyDuration = 80.0;
						if (!GetNumberArg(Args, TEXT("duration_ms"), NotifyDuration))
						{
							NotifyDuration = 80.0;
						}
						NotifyDuration = FMath::Clamp(NotifyDuration, 10.0, 60000.0);
						AgentOverlay::NotifyGameAction(Action, Key.ToString(), NotifyDuration);
					}
					else
					{
						AgentOverlay::NotifyGameAction(Action, Key.ToString());
					}
				}
				OutData->SetBoolField(TEXT("sent"), bSent);
				OutData->SetBoolField(TEXT("keyDown"), Controller->IsInputKeyDown(Key));
				return true;
			}

			if (Action == TEXT("release_all"))
			{
				int32 Released = 0;
				if (TSet<FKey>* Keys = GPressedKeys.Find(Controller))
				{
					for (const FKey& Key : *Keys)
					{
						if (SendKeyEvent(Controller, Key, IE_Released))
						{
							++Released;
						}
					}
					Keys->Reset();
				}
				OutData->SetNumberField(TEXT("released"), Released);
				AgentOverlay::NotifyGameAction(TEXT("release_all"));
				return true;
			}

			if (Action == TEXT("look_delta"))
			{
				double YawDelta = 0.0;
				double PitchDelta = 0.0;
				GetNumberArg(Args, TEXT("yaw"), YawDelta);
				GetNumberArg(Args, TEXT("pitch"), PitchDelta);
				const FRotator Before = Controller->GetControlRotation();
				if (YawDelta != 0.0)
				{
					Controller->AddYawInput(static_cast<float>(YawDelta));
				}
				if (PitchDelta != 0.0)
				{
					Controller->AddPitchInput(static_cast<float>(PitchDelta));
				}
				OutData->SetObjectField(TEXT("before"), RotatorToJson(Before));
				OutData->SetNumberField(TEXT("appliedYaw"), YawDelta);
				OutData->SetNumberField(TEXT("appliedPitch"), PitchDelta);
				AgentOverlay::NotifyGameAction(TEXT("look_delta"));
				return true;
			}

			if (Action == TEXT("look_at"))
			{
				FVector TargetLocation;
				const FString TargetActor = GetStringArg(Args, TEXT("actor"));
				if (!TargetActor.IsEmpty())
				{
					AActor* Target = ResolveActor(World, TargetActor, OutError);
					if (Target == nullptr)
					{
						return false;
					}
					TargetLocation = Target->GetActorLocation();
					OutData->SetStringField(TEXT("targetActor"), Target->GetPathName());
				}
				else if (!ParseVectorField(Args, TEXT("target"), TargetLocation))
				{
					OutError = TEXT("look_at 需要 actor（game_actors 返回的 id）或 target（{x,y,z} / [x,y,z]）");
					return false;
				}

				FRotator Desired;
				FString AimSolver;
				double AimResidualCm = -1.0;
				if (!SolveAimRotation(Controller, TargetLocation, Desired, AimSolver, AimResidualCm))
				{
					OutError = TEXT("无法求解目标瞄准角（目标位置与视点重合或无效）");
					return false;
				}
				const FRotator CurrentControl = Controller->GetControlRotation();
				const float CurrentPitch = FRotator::NormalizeAxis(CurrentControl.Pitch);
				const float CurrentYaw = FRotator::NormalizeAxis(CurrentControl.Yaw);
				// 弹簧臂 SocketOffset 会随控制旋转变化；用部分步长做阻尼迭代，
				// 由 ghosttown.pie.look_at 轮询重试，避免近距离目标被一步过冲。
				constexpr float AimGain = 0.75f;
				const float YawDelta = FMath::FindDeltaAngleDegrees(CurrentYaw, Desired.Yaw) * AimGain;
				const float PitchDelta = (Desired.Pitch - CurrentPitch) * AimGain;

				if (YawDelta != 0.0f)
				{
					Controller->AddYawInput(YawDelta);
				}
				if (PitchDelta != 0.0f)
				{
					Controller->AddPitchInput(PitchDelta);
				}

				FVector ViewLocation;
				FRotator ViewRotation;
				GetControllerViewPoint(Controller, ViewLocation, ViewRotation);
				OutData->SetObjectField(TEXT("targetLocation"), VectorToJson(TargetLocation));
				OutData->SetObjectField(TEXT("viewLocation"), VectorToJson(ViewLocation));
				OutData->SetObjectField(TEXT("viewRotation"), RotatorToJson(ViewRotation));
				OutData->SetObjectField(TEXT("controlRotation"), RotatorToJson(CurrentControl));
				OutData->SetObjectField(TEXT("desiredRotation"), RotatorToJson(Desired));
				OutData->SetNumberField(TEXT("appliedYaw"), YawDelta);
				OutData->SetNumberField(TEXT("appliedPitch"), PitchDelta);
				OutData->SetStringField(TEXT("solver"), AimSolver);
				OutData->SetNumberField(TEXT("solverResidualCm"), AimResidualCm);
				AgentOverlay::NotifyGameAction(TEXT("look_at"));
				return true;
			}

			OutError = FString::Printf(TEXT("未知 game_input action: %s（支持 key_down / key_up / tap / hold / release_all / look_delta / look_at / teleport）"), *Action);
			return false;
		}
	}

	bool GameActors(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		UWorld* World = RequireGameWorld(OutError);
		if (World == nullptr)
		{
			return false;
		}
		const FString ClassFilter = GetStringArg(Args, TEXT("class"));
		const FString NameFilter = GetStringArg(Args, TEXT("name"));
		const FString LabelFilter = GetStringArg(Args, TEXT("label"));
		const FString TagFilter = GetStringArg(Args, TEXT("tag"));
		const int32 Limit = FMath::Clamp(GetIntArg(Args, TEXT("limit"), 100), 1, 2000);
		const TArray<FString> Props = GetStringArrayArg(Args, TEXT("props"));
		UClass* ResolvedClass = ClassFilter.IsEmpty() ? nullptr : FindClassByName(ClassFilter);

		FVector NearLocation = FVector::ZeroVector;
		const bool bNear = ParseVectorField(Args, TEXT("near"), NearLocation);
		double Radius = 0.0;
		if (bNear)
		{
			if (!GetNumberArg(Args, TEXT("radius"), Radius))
			{
				Radius = 500.0;
			}
			Radius = FMath::Max(0.0, Radius);
		}

		TArray<AActor*> Matched;
		for (TActorIterator<AActor> It(World); It; ++It)
		{
			AActor* Actor = *It;
			if (!IsValid(Actor) || Actor->IsActorBeingDestroyed())
			{
				continue;
			}
			if (!ClassFilter.IsEmpty())
			{
				const bool bClassMatch = ResolvedClass != nullptr
					? Actor->IsA(ResolvedClass)
					: ClassHierarchyContains(Actor->GetClass(), ClassFilter);
				if (!bClassMatch)
				{
					continue;
				}
			}
			if (!NameFilter.IsEmpty() && !Actor->GetName().Contains(NameFilter, ESearchCase::IgnoreCase))
			{
				continue;
			}
#if WITH_EDITOR
			if (!LabelFilter.IsEmpty() && !Actor->GetActorLabel().Contains(LabelFilter, ESearchCase::IgnoreCase))
			{
				continue;
			}
#endif
			if (!TagFilter.IsEmpty() && !Actor->Tags.Contains(FName(*TagFilter)))
			{
				continue;
			}
			if (bNear && FVector::Dist(Actor->GetActorLocation(), NearLocation) > Radius)
			{
				continue;
			}
			Matched.Add(Actor);
		}
		Matched.Sort([](const AActor& A, const AActor& B)
		{
			return A.GetPathName() < B.GetPathName();
		});

		const int32 Total = Matched.Num();
		const int32 Count = FMath::Min(Total, Limit);
		TArray<TSharedPtr<FJsonValue>> ActorValues;
		for (int32 Index = 0; Index < Count; ++Index)
		{
			TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
			FillActorJson(Matched[Index], Props, Entry);
			ActorValues.Add(MakeShared<FJsonValueObject>(Entry));
		}
		OutData->SetArrayField(TEXT("actors"), ActorValues);
		OutData->SetNumberField(TEXT("count"), Count);
		OutData->SetNumberField(TEXT("total"), Total);
		OutData->SetBoolField(TEXT("truncated"), Total > Count);
		return true;
	}

	bool GameObject(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		UWorld* World = RequireGameWorld(OutError);
		if (World == nullptr)
		{
			return false;
		}
		FString ActorId = GetStringArg(Args, TEXT("actor"));
		if (ActorId.IsEmpty())
		{
			ActorId = GetStringArg(Args, TEXT("id"));
		}
		AActor* Actor = ResolveActor(World, ActorId, OutError);
		if (Actor == nullptr)
		{
			return false;
		}
		const TArray<FString> Props = GetStringArrayArg(Args, TEXT("props"));
		OutData->SetBoolField(TEXT("found"), true);
		FillActorJson(Actor, Props, OutData);
		return true;
	}

	bool GameComponents(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		UWorld* World = RequireGameWorld(OutError);
		if (World == nullptr)
		{
			return false;
		}
		AActor* Actor = nullptr;
		const FString ActorId = GetStringArg(Args, TEXT("actor"));
		if (!ActorId.IsEmpty())
		{
			Actor = ResolveActor(World, ActorId, OutError);
			if (Actor == nullptr)
			{
				return false;
			}
		}
		else if (APlayerController* Controller = ResolvePlayerController(World, Args))
		{
			Actor = Controller->GetPawn();
		}
		if (Actor == nullptr)
		{
			OutError = TEXT("没有可检查的 Actor（可传 actor，或先确保 PIE 玩家 Pawn 已生成）");
			return false;
		}

		TArray<UActorComponent*> Components;
		Actor->GetComponents(Components);
		Components.Sort([](const UActorComponent& A, const UActorComponent& B)
		{
			return A.GetName() < B.GetName();
		});
		const TArray<FString> Props = GetStringArrayArg(Args, TEXT("props"));
		const int32 MaxDepth = FMath::Clamp(GetIntArg(Args, TEXT("depth"), 3), 0, 8);
		TArray<TSharedPtr<FJsonValue>> Values;
		for (UActorComponent* Component : Components)
		{
			if (Component == nullptr)
			{
				continue;
			}
			TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
			Entry->SetStringField(TEXT("id"), Component->GetPathName());
			Entry->SetStringField(TEXT("name"), Component->GetName());
			Entry->SetStringField(TEXT("class"), Component->GetClass()->GetName());
			Entry->SetStringField(TEXT("classPath"), Component->GetClass()->GetPathName());
			if (USceneComponent* Scene = Cast<USceneComponent>(Component))
			{
				Entry->SetObjectField(TEXT("location"), VectorToJson(Scene->GetComponentLocation()));
				Entry->SetObjectField(TEXT("rotation"), RotatorToJson(Scene->GetComponentRotation()));
				Entry->SetObjectField(TEXT("relativeLocation"), VectorToJson(Scene->GetRelativeLocation()));
				Entry->SetObjectField(TEXT("relativeRotation"), RotatorToJson(Scene->GetRelativeRotation()));
				if (USceneComponent* Parent = Scene->GetAttachParent())
				{
					Entry->SetStringField(TEXT("parent"), Parent->GetName());
				}
			}
			if (USpringArmComponent* Boom = Cast<USpringArmComponent>(Component))
			{
				Entry->SetNumberField(TEXT("targetArmLength"), Boom->TargetArmLength);
				Entry->SetObjectField(TEXT("socketOffset"), VectorToJson(Boom->SocketOffset));
				Entry->SetObjectField(TEXT("targetOffset"), VectorToJson(Boom->TargetOffset));
				Entry->SetObjectField(TEXT("targetRotation"), RotatorToJson(Boom->GetTargetRotation()));
				Entry->SetObjectField(TEXT("unfixedCameraPosition"), VectorToJson(Boom->GetUnfixedCameraPosition()));
				Entry->SetBoolField(TEXT("usePawnControlRotation"), Boom->bUsePawnControlRotation);
				Entry->SetBoolField(TEXT("collisionFixApplied"), Boom->IsCollisionFixApplied());
				Entry->SetNumberField(TEXT("probeSize"), Boom->ProbeSize);
			}
			if (UCameraComponent* Camera = Cast<UCameraComponent>(Component))
			{
				Entry->SetNumberField(TEXT("fieldOfView"), Camera->FieldOfView);
				Entry->SetBoolField(TEXT("usePawnControlRotation"), Camera->bUsePawnControlRotation);
			}
			if (Props.Num() > 0)
			{
				TSharedPtr<FJsonObject> ComponentProps = MakeShared<FJsonObject>();
				TArray<FString> MissingProps;
				FillReflectedProperties(
					Component, Props, MaxDepth, false, ComponentProps, MissingProps);
				Entry->SetObjectField(TEXT("properties"), ComponentProps);
				if (MissingProps.Num() > 0)
				{
					TArray<TSharedPtr<FJsonValue>> MissingValues;
					for (const FString& Name : MissingProps)
					{
						MissingValues.Add(MakeShared<FJsonValueString>(Name));
					}
					Entry->SetArrayField(TEXT("missingProperties"), MissingValues);
				}
			}
			Values.Add(MakeShared<FJsonValueObject>(Entry));
		}
		OutData->SetStringField(TEXT("actor"), Actor->GetPathName());
		OutData->SetNumberField(TEXT("count"), Values.Num());
		OutData->SetArrayField(TEXT("components"), Values);
		OutData->SetNumberField(TEXT("depth"), MaxDepth);
		return true;
	}

	bool GameExec(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		UWorld* World = RequireGameWorld(OutError);
		if (World == nullptr)
		{
			return false;
		}
		const FString Command = GetStringArg(Args, TEXT("cmd"));
		if (Command.IsEmpty())
		{
			OutError = TEXT("缺少必填参数 cmd");
			return false;
		}

		struct FCaptureDevice : public FOutputDevice
		{
			FString Text;
			virtual void Serialize(const TCHAR* Value, ELogVerbosity::Type /*Verbosity*/, const FName& /*Category*/) override
			{
				if (Value && *Value)
				{
					Text += Value;
					Text += TEXT("\n");
				}
			}
		};

		FCaptureDevice Capture;
		const bool bHandled = GEngine != nullptr && GEngine->Exec(World, *Command, Capture);
		OutData->SetStringField(TEXT("cmd"), Command);
		OutData->SetStringField(TEXT("output"), Capture.Text);
		OutData->SetBoolField(TEXT("handled"), bHandled);
		if (!bHandled)
		{
			OutError = FString::Printf(TEXT("PIE 世界未认领控制台命令: %s（输出: %s）"), *Command, *Capture.Text);
			return false;
		}
		return true;
	}

	bool GameTrace(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		UWorld* World = RequireGameWorld(OutError);
		if (World == nullptr)
		{
			return false;
		}

		APlayerController* Controller = ResolvePlayerController(World, Args);
		FVector TraceStart = FVector::ZeroVector;
		FRotator TraceRotation = FRotator::ZeroRotator;
		const bool bExplicitStart = ParseVectorField(Args, TEXT("start"), TraceStart);
		if (bExplicitStart)
		{
			ParseRotatorField(Args, TEXT("rotation"), TraceRotation);
		}
		else
		{
			if (Controller == nullptr || Controller->PlayerCameraManager == nullptr)
			{
				OutError = TEXT("game_trace 未提供 start 时需要一个带 PlayerCameraManager 的 PIE 玩家");
				return false;
			}
			TraceStart = Controller->PlayerCameraManager->GetCameraLocation();
			TraceRotation = Controller->PlayerCameraManager->GetCameraRotation();
		}

		FVector TraceEnd = FVector::ZeroVector;
		if (!ParseVectorField(Args, TEXT("end"), TraceEnd))
		{
			FVector Direction = TraceRotation.Vector();
			FVector ExplicitDirection = FVector::ZeroVector;
			if (ParseVectorField(Args, TEXT("direction"), ExplicitDirection))
			{
				if (ExplicitDirection.IsNearlyZero())
				{
					OutError = TEXT("game_trace 的 direction 不能为零向量");
					return false;
				}
				Direction = ExplicitDirection.GetSafeNormal();
			}
			double Distance = 10000.0;
			if (!GetNumberArg(Args, TEXT("distance"), Distance))
			{
				Distance = 10000.0;
			}
			if (Distance <= 0.0 || Distance > 10000000.0)
			{
				OutError = TEXT("game_trace 的 distance 必须在 (0, 10000000] 范围内");
				return false;
			}
			TraceEnd = TraceStart + Direction * Distance;
		}

		const FString ProfileName = GetStringArg(Args, TEXT("profile")).TrimStartAndEnd();
		const FString ChannelName = ProfileName.IsEmpty()
			? GetStringArg(Args, TEXT("channel"), TEXT("weapon")).ToLower()
			: FString(TEXT("profile"));
		ECollisionChannel Channel = ECC_Visibility;
		if (!ProfileName.IsEmpty())
		{
			// Profile traces are resolved after argument validation below.
		}
		else if (ChannelName == TEXT("weapon"))
		{
			Channel = ECC_GameTraceChannel2;
		}
		else if (ChannelName == TEXT("weapon_capsule"))
		{
			Channel = ECC_GameTraceChannel3;
		}
		else if (ChannelName == TEXT("interaction"))
		{
			Channel = ECC_GameTraceChannel1;
		}
		else if (ChannelName == TEXT("visibility"))
		{
			Channel = ECC_Visibility;
		}
		else if (ChannelName == TEXT("camera"))
		{
			Channel = ECC_Camera;
		}
		else if (ChannelName == TEXT("worldstatic"))
		{
			Channel = ECC_WorldStatic;
		}
		else if (ChannelName == TEXT("worlddynamic"))
		{
			Channel = ECC_WorldDynamic;
		}
		else if (ChannelName == TEXT("pawn"))
		{
			Channel = ECC_Pawn;
		}
		else if (ChannelName == TEXT("physicsbody"))
		{
			Channel = ECC_PhysicsBody;
		}
		else
		{
			OutError = FString::Printf(
				TEXT("game_trace 不支持 channel=%s（支持 weapon / weapon_capsule / interaction / visibility / camera / worldstatic / worlddynamic / pawn / physicsbody）"),
				*ChannelName);
			return false;
		}

		FCollisionQueryParams TraceParams(SCENE_QUERY_STAT(AgentGameTrace), /*bTraceComplex=*/ true);
		const TArray<FString> IgnoredIds = GetStringArrayArg(Args, TEXT("ignore_actors"));
		int32 IgnoredActorCount = 0;
		if (GetBoolArg(Args, TEXT("ignore_pawn"), true) && Controller != nullptr)
		{
			if (APawn* Pawn = Controller->GetPawn())
			{
				TraceParams.AddIgnoredActor(Pawn);
				++IgnoredActorCount;
				TArray<AActor*> AttachedActors;
				Pawn->GetAttachedActors(/*out*/ AttachedActors);
				for (AActor* Attached : AttachedActors)
				{
					if (IsValid(Attached))
					{
						TraceParams.AddIgnoredActor(Attached);
						++IgnoredActorCount;
					}
				}
			}
		}
		for (const FString& ActorId : IgnoredIds)
		{
			FString ResolveError;
			if (AActor* Ignored = ResolveActor(World, ActorId, ResolveError))
			{
				TraceParams.AddIgnoredActor(Ignored);
				++IgnoredActorCount;
			}
		}

		FHitResult Hit;
		bool bAnyHit = false;
		bool bBlockingHit = false;
		int32 HitCount = 0;
		if (!ProfileName.IsEmpty())
		{
			TArray<FHitResult> Hits;
			bAnyHit = World->LineTraceMultiByProfile(
				Hits, TraceStart, TraceEnd, FName(*ProfileName), TraceParams);
			HitCount = Hits.Num();
			if (bAnyHit && HitCount > 0)
			{
				Hit = Hits[0];
				bBlockingHit = Hit.bBlockingHit;
			}
		}
		else
		{
			bBlockingHit = World->LineTraceSingleByChannel(
				Hit, TraceStart, TraceEnd, Channel, TraceParams);
			bAnyHit = bBlockingHit;
			HitCount = bAnyHit ? 1 : 0;
		}

		OutData->SetObjectField(TEXT("traceStart"), VectorToJson(TraceStart));
		OutData->SetObjectField(TEXT("traceEnd"), VectorToJson(TraceEnd));
		OutData->SetStringField(TEXT("channel"), ChannelName);
		OutData->SetStringField(TEXT("profile"), ProfileName);
		OutData->SetBoolField(TEXT("fromCamera"), !bExplicitStart);
		OutData->SetNumberField(TEXT("ignoredActorCount"), IgnoredActorCount);
		OutData->SetBoolField(TEXT("blockingHit"), bBlockingHit);
		OutData->SetBoolField(TEXT("anyHit"), bAnyHit);
		OutData->SetBoolField(TEXT("overlapHit"), bAnyHit && !bBlockingHit);
		OutData->SetNumberField(TEXT("hitCount"), HitCount);
		OutData->SetNumberField(TEXT("traceDistanceCm"), FVector::Dist(TraceStart, TraceEnd));
		if (!bAnyHit)
		{
			OutData->SetStringField(TEXT("actorId"), FString());
			OutData->SetStringField(TEXT("actorName"), FString());
			OutData->SetStringField(TEXT("actorClass"), FString());
			OutData->SetStringField(TEXT("actorClassPath"), FString());
			OutData->SetStringField(TEXT("componentName"), FString());
			OutData->SetStringField(TEXT("componentClass"), FString());
			OutData->SetNumberField(TEXT("distanceCm"), FVector::Dist(TraceStart, TraceEnd));
			return true;
		}

		AActor* HitActor = Hit.GetActor();
		UPrimitiveComponent* HitComponent = Hit.GetComponent();
		OutData->SetStringField(TEXT("actorId"), HitActor ? HitActor->GetPathName() : FString());
		OutData->SetStringField(TEXT("actorName"), HitActor ? HitActor->GetName() : FString());
		OutData->SetStringField(TEXT("actorClass"), HitActor ? HitActor->GetClass()->GetName() : FString());
		OutData->SetStringField(TEXT("actorClassPath"), HitActor ? HitActor->GetClass()->GetPathName() : FString());
		OutData->SetStringField(TEXT("componentName"), HitComponent ? HitComponent->GetName() : FString());
		OutData->SetStringField(TEXT("componentClass"), HitComponent ? HitComponent->GetClass()->GetName() : FString());
		OutData->SetObjectField(TEXT("impactPoint"), VectorToJson(Hit.ImpactPoint));
		OutData->SetObjectField(TEXT("impactNormal"), VectorToJson(Hit.ImpactNormal));
		OutData->SetNumberField(TEXT("distanceCm"), FVector::Dist(TraceStart, Hit.ImpactPoint));
		return true;
	}

	bool GameInput(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		return RunGameInputAction(Args, OutData, OutError);
	}

	bool GameInputBindings(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		UWorld* World = RequireGameWorld(OutError);
		if (World == nullptr)
		{
			return false;
		}
		APlayerController* Controller = ResolvePlayerController(World, Args);
		if (Controller == nullptr)
		{
			OutError = TEXT("PIE 世界里没有 PlayerController，无法读取 EnhancedInput 映射。");
			return false;
		}
		ULocalPlayer* LocalPlayer = Controller->GetLocalPlayer();
		UEnhancedInputLocalPlayerSubsystem* InputSubsystem = LocalPlayer
			? ULocalPlayer::GetSubsystem<UEnhancedInputLocalPlayerSubsystem>(LocalPlayer)
			: nullptr;
		UEnhancedPlayerInput* PlayerInput = InputSubsystem ? InputSubsystem->GetPlayerInput() : nullptr;
		if (PlayerInput == nullptr)
		{
			OutError = TEXT("PlayerController 没有 EnhancedInput 子系统或 PlayerInput（可能输入尚未初始化）。");
			return false;
		}

		auto MappingToJson = [](const FEnhancedActionKeyMapping& Mapping)
		{
			TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
			Entry->SetStringField(TEXT("action"), Mapping.Action ? Mapping.Action->GetPathName() : FString());
			Entry->SetStringField(TEXT("actionName"), Mapping.Action ? Mapping.Action->GetName() : FString());
			Entry->SetStringField(TEXT("key"), Mapping.Key.ToString());
			TArray<TSharedPtr<FJsonValue>> Triggers;
			for (const TObjectPtr<UInputTrigger>& Trigger : Mapping.Triggers)
			{
				Triggers.Add(MakeShared<FJsonValueString>(Trigger ? Trigger->GetClass()->GetName() : FString()));
			}
			Entry->SetArrayField(TEXT("triggers"), Triggers);
			TArray<TSharedPtr<FJsonValue>> Modifiers;
			for (const TObjectPtr<UInputModifier>& Modifier : Mapping.Modifiers)
			{
				Modifiers.Add(MakeShared<FJsonValueString>(Modifier ? Modifier->GetClass()->GetName() : FString()));
			}
			Entry->SetArrayField(TEXT("modifiers"), Modifiers);
			return Entry;
		};

		TArray<TSharedPtr<FJsonValue>> ContextValues;
		for (TObjectIterator<UInputMappingContext> It; It; ++It)
		{
			const UInputMappingContext* Context = *It;
			if (!IsValid(Context) || Context->IsTemplate())
			{
				continue;
			}
			int32 Priority = 0;
			if (!InputSubsystem->HasMappingContext(Context, Priority))
			{
				continue;
			}
			TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
			Entry->SetStringField(TEXT("context"), Context->GetPathName());
			Entry->SetNumberField(TEXT("priority"), Priority);
			Entry->SetNumberField(TEXT("mappingCount"), Context->GetMappings().Num());
			ContextValues.Add(MakeShared<FJsonValueObject>(Entry));
		}
		OutData->SetArrayField(TEXT("contexts"), ContextValues);

		TArray<TSharedPtr<FJsonValue>> AppliedMappings;
		// 5.7 把生效映射数组放成了 protected；通过 UPROPERTY 反射只读检查，避免依赖私有 C++ API。
		if (FArrayProperty* ArrayProp = FindFProperty<FArrayProperty>(
			UEnhancedPlayerInput::StaticClass(), TEXT("EnhancedActionMappings")))
		{
			if (FStructProperty* Inner = CastField<FStructProperty>(ArrayProp->Inner))
			{
				if (Inner->Struct == FEnhancedActionKeyMapping::StaticStruct())
				{
					FScriptArrayHelper Helper(ArrayProp, ArrayProp->ContainerPtrToValuePtr<void>(PlayerInput));
					for (int32 Index = 0; Index < Helper.Num(); ++Index)
					{
						const FEnhancedActionKeyMapping* Mapping =
							reinterpret_cast<const FEnhancedActionKeyMapping*>(Helper.GetElementPtr(Index));
						if (Mapping)
						{
							AppliedMappings.Add(MakeShared<FJsonValueObject>(MappingToJson(*Mapping)));
						}
					}
				}
			}
		}
		OutData->SetArrayField(TEXT("mappings"), AppliedMappings);
		OutData->SetNumberField(TEXT("contextCount"), ContextValues.Num());
		OutData->SetNumberField(TEXT("mappingCount"), AppliedMappings.Num());
		OutData->SetStringField(TEXT("controller"), Controller->GetPathName());

		const FString RequestedContext = GetStringArg(Args, TEXT("context"));
		if (!RequestedContext.IsEmpty())
		{
			if (!RequestedContext.StartsWith(TEXT("/")))
			{
				OutError = FString::Printf(
					TEXT("context 必须是 InputMappingContext 的长包路径（以 / 开头，例如 /Game/Input/IMC_Default），收到: %s"),
					*RequestedContext);
				return false;
			}
			FString PackageName = RequestedContext;
			UInputMappingContext* Asset = LoadObject<UInputMappingContext>(nullptr, *PackageName);
			if (Asset == nullptr)
			{
				const FString Normalized = NormalizePackageName(PackageName);
				const FString AssetPath = Normalized.Contains(TEXT("."))
					? Normalized
					: FString::Printf(TEXT("%s.%s"), *Normalized, *FPaths::GetBaseFilename(Normalized));
				Asset = LoadObject<UInputMappingContext>(nullptr, *AssetPath);
			}
			if (Asset == nullptr)
			{
				OutError = FString::Printf(TEXT("找不到 InputMappingContext: %s"), *RequestedContext);
				return false;
			}
			TArray<TSharedPtr<FJsonValue>> AssetMappings;
			for (const FEnhancedActionKeyMapping& Mapping : Asset->GetMappings())
			{
				AssetMappings.Add(MakeShared<FJsonValueObject>(MappingToJson(Mapping)));
			}
			OutData->SetStringField(TEXT("assetContext"), Asset->GetPathName());
			OutData->SetArrayField(TEXT("assetMappings"), AssetMappings);
			OutData->SetNumberField(TEXT("assetMappingCount"), AssetMappings.Num());
		}
		return true;
	}

	bool GameScreenshot(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		UWorld* World = FindGameWorld();
		if (World == nullptr)
		{
			OutError = TEXT("当前没有正在运行的游戏世界（PIE 或独立运行的游戏）");
			return false;
		}
		UGameViewportClient* Client = World->GetGameViewport();
		TSharedPtr<SViewport> ViewportWidget = Client ? Client->GetGameViewportWidget() : nullptr;
		if (!ViewportWidget.IsValid())
		{
			OutError = TEXT("游戏视口还没有创建（游戏世界尚未初始化出视口）");
			return false;
		}
		FString Path = GetStringArg(Args, TEXT("path"));
		if (Path.IsEmpty())
		{
			Path = FString::Printf(TEXT("Saved/FlowwrightArtifacts/game-%s.png"),
				*FDateTime::Now().ToString(TEXT("%Y%m%d-%H%M%S")));
		}
		FIntRect Crop;
		double X = 0.0, Y = 0.0, W = 0.0, H = 0.0;
		const bool bHasW = GetNumberArg(Args, TEXT("w"), W);
		const bool bHasH = GetNumberArg(Args, TEXT("h"), H);
		if (bHasW && bHasH && W > 0.0 && H > 0.0)
		{
			GetNumberArg(Args, TEXT("x"), X);
			GetNumberArg(Args, TEXT("y"), Y);
			Crop = FIntRect(
				static_cast<int32>(X),
				static_cast<int32>(Y),
				static_cast<int32>(X + W),
				static_cast<int32>(Y + H));
		}
		const FVector2D ViewportSize = ViewportWidget->GetTickSpaceGeometry().GetLocalSize();
		const int32 MaxX = FMath::RoundToInt(ViewportSize.X);
		const int32 MaxY = FMath::RoundToInt(ViewportSize.Y);
		if (!Crop.IsEmpty())
		{
			FIntRect& Clamped = Crop;
			Clamped.Min.X = FMath::Clamp(Clamped.Min.X, 0, MaxX);
			Clamped.Min.Y = FMath::Clamp(Clamped.Min.Y, 0, MaxY);
			Clamped.Max.X = FMath::Clamp(Clamped.Max.X, 0, MaxX);
			Clamped.Max.Y = FMath::Clamp(Clamped.Max.Y, 0, MaxY);
			if (Clamped.Width() < 2 || Clamped.Height() < 2)
			{
				OutError = TEXT("裁剪框完全落在游戏视口外");
				return false;
			}
		}
		TArray<FColor> Pixels;
		FIntVector Size(0, 0, 0);
		// Slate 离屏渲染游戏视口 widget：锁屏 / 最小化时也能出图（与旧 game_screenshot 同一机制）。
		// 视口内的 HUD overlay 是独立于 SViewport 的兄弟 widget，默认不会被截进来；
		// include_overlay=true 时用 CompositeViewportHudIntoPixels 软件合成。
		if (!FSlateApplication::Get().TakeScreenshot(ViewportWidget.ToSharedRef(), Crop, Pixels, Size))
		{
			OutError = TEXT("Slate 拒绝渲染游戏视口");
			return false;
		}
		for (FColor& Pixel : Pixels)
		{
			Pixel.A = 255;
		}
		const bool bIncludeOverlay = GetBoolArg(Args, TEXT("include_overlay"), false);
		if (bIncludeOverlay)
		{
			AgentOverlay::CompositeViewportHudIntoPixels(Pixels, FIntPoint(Size.X, Size.Y), ViewportSize, Crop);
		}
		const FString FullTarget = FPaths::IsRelative(Path) ? FPaths::Combine(FPaths::ProjectDir(), Path) : Path;
		const FString SavedPath = FPaths::ConvertRelativePathToFull(FullTarget);
		IFileManager::Get().MakeDirectory(*FPaths::GetPath(SavedPath), true);
		TArray64<uint8> Compressed;
		FImageUtils::PNGCompressImageArray(Size.X, Size.Y, Pixels, Compressed);
		if (!FFileHelper::SaveArrayToFile(Compressed, *SavedPath))
		{
			OutError = FString::Printf(TEXT("写文件失败: %s"), *SavedPath);
			return false;
		}
		OutData->SetStringField(TEXT("path"), SavedPath);
		OutData->SetNumberField(TEXT("width"), Size.X);
		OutData->SetNumberField(TEXT("height"), Size.Y);
		// pieRunning 是拆分前 pie_screenshot 的兼容字段（evidence.capture 的 schema 要求 boolean）：
		// PIE 或独立运行的游戏世界已开始运行即为 true；worldReady 是同义的工作世界就绪标记。
		const bool bRunning = World->HasBegunPlay();
		OutData->SetBoolField(TEXT("pieRunning"), bRunning);
		OutData->SetBoolField(TEXT("worldReady"), bRunning);
		return true;
	}

	bool GameReflect(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		UWorld* World = RequireGameWorld(OutError);
		if (World == nullptr)
		{
			return false;
		}

		UObject* Target = nullptr;
		const FString ObjectPath = GetStringArg(Args, TEXT("objectPath"));
		if (!ObjectPath.IsEmpty())
		{
			Target = StaticFindObject(UObject::StaticClass(), nullptr, *ObjectPath);
			if (Target == nullptr)
			{
				Target = FindObject<UObject>(nullptr, *ObjectPath);
			}
		}
		if (Target == nullptr)
		{
			const FString ActorId = GetStringArg(Args, TEXT("actor"));
			if (!ActorId.IsEmpty())
			{
				FString ActorError;
				Target = ResolveActor(World, ActorId, ActorError);
				if (Target == nullptr)
				{
					OutError = ActorError;
					return false;
				}
			}
		}
		if (Target == nullptr)
		{
			const FString SubsystemName = GetStringArg(Args, TEXT("subsystem"));
			if (!SubsystemName.IsEmpty())
			{
				UClass* Class = FindClassByName(SubsystemName);
				if (Class == nullptr)
				{
					OutError = FString::Printf(
						TEXT("找不到 UClass: %s（如果刚新增/改过 C++，确认编辑器加载的是新 DLL）"),
						*SubsystemName);
					return false;
				}
				Target = FindWorldSubsystemObject(World, Class);
				if (Target == nullptr)
				{
					OutError = FString::Printf(
						TEXT("PIE 世界 %s 里找不到 %s 的实例"), *World->GetName(), *SubsystemName);
					return false;
				}
			}
		}
		if (Target == nullptr)
		{
			OutError = TEXT("game_reflect 需要 objectPath、actor 或 subsystem（至少一个能解析到 UObject）");
			return false;
		}

		TArray<FString> Props = GetStringArrayArg(Args, TEXT("props"));
		const FString SingleProperty = GetStringArg(Args, TEXT("property"));
		if (!SingleProperty.IsEmpty())
		{
			Props.AddUnique(SingleProperty);
		}
		const int32 MaxDepth = FMath::Clamp(GetIntArg(Args, TEXT("depth"), 3), 0, 8);

		TSharedPtr<FJsonObject> PropsObj = MakeShared<FJsonObject>();
		TArray<FString> MissingProps;
		FillReflectedProperties(Target, Props, MaxDepth, true, PropsObj, MissingProps);

		OutData->SetBoolField(TEXT("found"), true);
		OutData->SetStringField(TEXT("id"), Target->GetPathName());
		OutData->SetStringField(TEXT("name"), Target->GetName());
		OutData->SetStringField(TEXT("class"), Target->GetClass()->GetName());
		OutData->SetStringField(TEXT("classPath"), Target->GetClass()->GetPathName());
		OutData->SetNumberField(TEXT("depth"), MaxDepth);
		OutData->SetObjectField(TEXT("properties"), PropsObj);
		if (MissingProps.Num() > 0)
		{
			TArray<TSharedPtr<FJsonValue>> MissingValues;
			for (const FString& Name : MissingProps)
			{
				MissingValues.Add(MakeShared<FJsonValueString>(Name));
			}
			OutData->SetArrayField(TEXT("missingProperties"), MissingValues);
		}
		return true;
	}

	bool GameObjectJson(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		UWorld* World = RequireGameWorld(OutError);
		if (World == nullptr)
		{
			return false;
		}
		FString ActorId = GetStringArg(Args, TEXT("actor"));
		if (ActorId.IsEmpty())
		{
			ActorId = GetStringArg(Args, TEXT("id"));
		}
		AActor* Actor = ResolveActor(World, ActorId, OutError);
		if (Actor == nullptr)
		{
			return false;
		}
		const FString Function = GetStringArg(Args, TEXT("function"));
		if (Function.IsEmpty())
		{
			OutError = TEXT("缺少必填参数 function（要调用的无参 UFUNCTION 名，返回 FString JSON）");
			return false;
		}
		FString JsonText;
		if (!InvokeStringFunction(Actor, Function, JsonText, OutError))
		{
			return false;
		}
		TSharedPtr<FJsonObject> Parsed;
		const bool bParsed = ParseJsonObject(JsonText, Parsed);
		OutData->SetStringField(TEXT("actor"), Actor->GetPathName());
		OutData->SetStringField(TEXT("function"), Function);
		OutData->SetStringField(TEXT("json"), JsonText);
		if (bParsed)
		{
			OutData->SetObjectField(TEXT("result"), Parsed);
		}
		return true;
	}

	bool GameSubsystemJson(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		UWorld* World = RequireGameWorld(OutError);
		if (World == nullptr)
		{
			return false;
		}
		const FString ClassName = GetStringArg(Args, TEXT("class"));
		if (ClassName.IsEmpty())
		{
			OutError = TEXT("缺少必填参数 class（UClass 短名或完整脚本路径）");
			return false;
		}
		UClass* Class = FindClassByName(ClassName);
		if (Class == nullptr)
		{
			OutError = FString::Printf(TEXT("找不到 UClass: %s（如果刚新增/改过 C++，确认编辑器加载的是新 DLL）"), *ClassName);
			return false;
		}
		UObject* Object = FindWorldSubsystemObject(World, Class);
		if (Object == nullptr)
		{
			OutError = FString::Printf(TEXT("PIE 世界 %s 里找不到 %s 的实例"), *World->GetName(), *ClassName);
			return false;
		}
		const FString Function = GetStringArg(Args, TEXT("function"));
		if (Function.IsEmpty())
		{
			OutError = TEXT("缺少必填参数 function（要调用的无参 UFUNCTION 名，返回 FString JSON）");
			return false;
		}
		FString JsonText;
		if (!InvokeStringFunction(Object, Function, JsonText, OutError))
		{
			return false;
		}
		TSharedPtr<FJsonObject> Parsed;
		const bool bParsed = ParseJsonObject(JsonText, Parsed);
		OutData->SetStringField(TEXT("class"), ClassName);
		OutData->SetStringField(TEXT("function"), Function);
		OutData->SetStringField(TEXT("json"), JsonText);
		if (bParsed)
		{
			OutData->SetObjectField(TEXT("result"), Parsed);
		}
		return true;
	}

	/**
	 * 当前游戏世界的状态（世界/玩家/GameMode 部分）：编辑器里的 pie_state 也会调它来填世界字段。
	 * 没有游戏世界时不报错：worldReady=false, ready=false。
	 */
	bool GameState(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		UWorld* World = FindGameWorld();
		if (World == nullptr)
		{
			OutData->SetBoolField(TEXT("worldReady"), false);
			OutData->SetBoolField(TEXT("ready"), false);
			return true;
		}

		OutData->SetBoolField(TEXT("worldReady"), World->HasBegunPlay());
		OutData->SetStringField(TEXT("map"), World->GetMapName());
		OutData->SetStringField(TEXT("package"), World->GetOutermost() ? World->GetOutermost()->GetName() : FString());
		OutData->SetStringField(TEXT("world"), World->GetName());
		OutData->SetNumberField(TEXT("timeSeconds"), World->GetTimeSeconds());
		OutData->SetNumberField(TEXT("realTimeSeconds"), World->GetRealTimeSeconds());
		OutData->SetStringField(TEXT("netMode"), LexToString(World->WorldType));

		if (AGameModeBase* GameMode = World->GetAuthGameMode())
		{
			OutData->SetStringField(TEXT("gameMode"), GameMode->GetClass()->GetName());
			OutData->SetStringField(TEXT("gameModeClass"), GameMode->GetClass()->GetPathName());
		}
		if (AGameStateBase* WorldGameState = World->GetGameState<AGameStateBase>())
		{
			OutData->SetStringField(TEXT("gameState"), WorldGameState->GetClass()->GetName());
		}

		TArray<TSharedPtr<FJsonValue>> Players;
		bool bAnyPawn = false;
		for (FConstPlayerControllerIterator It = World->GetPlayerControllerIterator(); It; ++It)
		{
			APlayerController* Controller = It->Get();
			if (!IsValid(Controller))
			{
				continue;
			}
			TSharedPtr<FJsonObject> Player = MakeShared<FJsonObject>();
			Player->SetStringField(TEXT("name"), Controller->GetName());
			Player->SetStringField(TEXT("id"), Controller->GetPathName());
			Player->SetStringField(TEXT("class"), Controller->GetClass()->GetName());
			Player->SetBoolField(TEXT("isLocal"), Controller->IsLocalController());
			Player->SetObjectField(TEXT("controlRotation"), RotatorToJson(Controller->GetControlRotation()));

			if (APawn* Pawn = Controller->GetPawn())
			{
				bAnyPawn = true;
				Player->SetBoolField(TEXT("hasPawn"), true);
				Player->SetStringField(TEXT("pawn"), Pawn->GetPathName());
				Player->SetStringField(TEXT("pawnName"), Pawn->GetName());
				Player->SetStringField(TEXT("pawnClass"), Pawn->GetClass()->GetName());
				Player->SetStringField(TEXT("pawnClassPath"), Pawn->GetClass()->GetPathName());
				Player->SetObjectField(TEXT("location"), VectorToJson(Pawn->GetActorLocation()));
				Player->SetObjectField(TEXT("rotation"), RotatorToJson(Pawn->GetActorRotation()));
				Player->SetObjectField(TEXT("velocity"), VectorToJson(Pawn->GetVelocity()));
			}
			else
			{
				Player->SetBoolField(TEXT("hasPawn"), false);
			}

			FVector ViewLocation;
			FRotator ViewRotation;
			GetControllerViewPoint(Controller, ViewLocation, ViewRotation);
			Player->SetObjectField(TEXT("viewLocation"), VectorToJson(ViewLocation));
			Player->SetObjectField(TEXT("viewRotation"), RotatorToJson(ViewRotation));
			if (APawn* Pawn = Controller->GetPawn())
			{
				const FString CurvePath = ConfiguredCameraOffsetCurve();
				UCurveVector* OffsetCurve = CurvePath.IsEmpty()
					? nullptr
					: LoadObject<UCurveVector>(nullptr, *CurvePath);
				if (OffsetCurve != nullptr)
				{
					const FVector PivotLocation = GetCameraPivotLocation(Pawn);
					const FVector CurveOffset = OffsetCurve->GetVectorValue(ViewRotation.Pitch);
					const FVector ExpectedCamera = PivotLocation + ViewRotation.RotateVector(CurveOffset);
					TSharedPtr<FJsonObject> Model = MakeShared<FJsonObject>();
					Model->SetObjectField(TEXT("pivot"), VectorToJson(PivotLocation));
					Model->SetObjectField(TEXT("curveOffset"), VectorToJson(CurveOffset));
					Model->SetObjectField(TEXT("expectedCamera"), VectorToJson(ExpectedCamera));
					Model->SetNumberField(TEXT("errorCm"), FVector::Dist(ExpectedCamera, ViewLocation));
					Player->SetObjectField(TEXT("cameraModel"), Model);
				}
			}
			Players.Add(MakeShared<FJsonValueObject>(Player));
		}
		OutData->SetArrayField(TEXT("players"), Players);
		OutData->SetBoolField(TEXT("ready"), World->HasBegunPlay() && Players.Num() > 0 && bAnyPawn);
		return true;
	}

	namespace
	{
		bool ToolGameState(const TSharedPtr<FJsonObject>& Args, AgentTools::FToolContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError) { return GameState(Args, OutData, OutError); }
		bool ToolGameActors(const TSharedPtr<FJsonObject>& Args, AgentTools::FToolContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError) { return GameActors(Args, OutData, OutError); }
		bool ToolGameObject(const TSharedPtr<FJsonObject>& Args, AgentTools::FToolContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError) { return GameObject(Args, OutData, OutError); }
		bool ToolGameComponents(const TSharedPtr<FJsonObject>& Args, AgentTools::FToolContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError) { return GameComponents(Args, OutData, OutError); }
		bool ToolGameExec(const TSharedPtr<FJsonObject>& Args, AgentTools::FToolContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError) { return GameExec(Args, OutData, OutError); }
		bool ToolGameTrace(const TSharedPtr<FJsonObject>& Args, AgentTools::FToolContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError) { return GameTrace(Args, OutData, OutError); }
		bool ToolGameInput(const TSharedPtr<FJsonObject>& Args, AgentTools::FToolContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError) { return GameInput(Args, OutData, OutError); }
		bool ToolGameInputBindings(const TSharedPtr<FJsonObject>& Args, AgentTools::FToolContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError) { return GameInputBindings(Args, OutData, OutError); }
		bool ToolGameScreenshot(const TSharedPtr<FJsonObject>& Args, AgentTools::FToolContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError) { return GameScreenshot(Args, OutData, OutError); }
		bool ToolGameReflect(const TSharedPtr<FJsonObject>& Args, AgentTools::FToolContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError) { return GameReflect(Args, OutData, OutError); }
		bool ToolGameObjectJson(const TSharedPtr<FJsonObject>& Args, AgentTools::FToolContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError) { return GameObjectJson(Args, OutData, OutError); }
		bool ToolGameSubsystemJson(const TSharedPtr<FJsonObject>& Args, AgentTools::FToolContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError) { return GameSubsystemJson(Args, OutData, OutError); }
	}

	void RegisterTools(FName Owner)
	{
		AgentTools::RegisterTool(Owner, TEXT("game_state"), &ToolGameState);
		AgentTools::RegisterTool(Owner, TEXT("game_actors"), &ToolGameActors);
		AgentTools::RegisterTool(Owner, TEXT("game_object"), &ToolGameObject);
		AgentTools::RegisterTool(Owner, TEXT("game_components"), &ToolGameComponents);
		AgentTools::RegisterTool(Owner, TEXT("game_exec"), &ToolGameExec);
		AgentTools::RegisterTool(Owner, TEXT("game_trace"), &ToolGameTrace);
		AgentTools::RegisterTool(Owner, TEXT("game_input"), &ToolGameInput);
		AgentTools::RegisterTool(Owner, TEXT("game_input_bindings"), &ToolGameInputBindings);
		AgentTools::RegisterTool(Owner, TEXT("game_screenshot"), &ToolGameScreenshot);
		AgentTools::RegisterTool(Owner, TEXT("game_reflect"), &ToolGameReflect);
		AgentTools::RegisterTool(Owner, TEXT("game_object_json"), &ToolGameObjectJson);
		AgentTools::RegisterTool(Owner, TEXT("game_subsystem_json"), &ToolGameSubsystemJson);
	}
}
