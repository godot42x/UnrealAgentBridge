#include "Asset/AssetObjectCodec.h"

#include "Asset/AssetExportFilter.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Engine/DataAsset.h"
#include "Policies/PrettyJsonPrintPolicy.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "JsonObjectConverter.h"
#include "UObject/UnrealType.h"

namespace AssetJsonExporter
{
	static constexpr int32 MaxInlineDepth = 16;

	static TSharedPtr<FJsonValue> MakeNullValue()
	{
		return MakeShared<FJsonValueNull>();
	}

	static FString GetObjectReferenceString(const UObject* Object)
	{
		return Object ? Object->GetPathName() : FString();
	}

	static bool ShouldInlineObject(const FProperty* Property)
	{
		if (!Property)
		{
			return false;
		}

		return Property->HasAnyPropertyFlags(CPF_PersistentInstance | CPF_InstancedReference);
	}

	static bool ShouldExportStructAsString(const UScriptStruct* StructType)
	{
		if (!StructType)
		{
			return false;
		}

		const FName StructName = StructType->GetFName();
		return StructName == TEXT("GameplayTag")
			|| StructName == TEXT("GameplayTagContainer")
			|| StructName == TEXT("PrimaryAssetId")
			|| StructName == TEXT("PrimaryAssetType")
			|| StructName == TEXT("SoftObjectPath")
			|| StructName == TEXT("TopLevelAssetPath")
			|| StructName == TEXT("Guid")
			|| StructName == TEXT("DateTime");
	}

	static FString ExportValueToString(const FProperty* Property, const void* ValuePtr, const UObject* OwnerObject)
	{
		if (!Property || !ValuePtr)
		{
			return FString();
		}

		FString ValueAsString;
		Property->ExportTextItem_Direct(ValueAsString, ValuePtr, nullptr, const_cast<UObject*>(OwnerObject), PPF_None, nullptr);
		return ValueAsString;
	}

	static TSharedPtr<FJsonObject> BuildExportObject(const UObject* Object, TSet<const UObject*>& ActiveObjects, int32 Depth);

	static void SerializeStructProperties(const UStruct* StructDefinition, const void* StructValue, const UObject* OwnerObject, const TSharedRef<FJsonObject>& OutObject, TSet<const UObject*>& ActiveObjects, int32 Depth);

	static TSharedPtr<FJsonValue> SerializePropertyValue(const FProperty* Property, const void* ValuePtr, const UObject* OwnerObject, TSet<const UObject*>& ActiveObjects, int32 Depth)
	{
		if (!Property || !ValuePtr)
		{
			return MakeNullValue();
		}

		if (const FBoolProperty* BoolProperty = CastField<FBoolProperty>(Property))
		{
			return MakeShared<FJsonValueBoolean>(BoolProperty->GetPropertyValue(ValuePtr));
		}

		if (const FEnumProperty* EnumProperty = CastField<FEnumProperty>(Property))
		{
			const int64 EnumValue = EnumProperty->GetUnderlyingProperty()->GetSignedIntPropertyValue(ValuePtr);
			const UEnum* Enum = EnumProperty->GetEnum();
			const FString EnumString = Enum ? Enum->GetNameStringByValue(EnumValue) : LexToString(EnumValue);
			return MakeShared<FJsonValueString>(EnumString);
		}

		if (const FByteProperty* ByteProperty = CastField<FByteProperty>(Property))
		{
			if (ByteProperty->Enum)
			{
				return MakeShared<FJsonValueString>(ByteProperty->Enum->GetNameStringByValue(ByteProperty->GetPropertyValue(ValuePtr)));
			}

			return MakeShared<FJsonValueNumber>(ByteProperty->GetPropertyValue(ValuePtr));
		}

		if (const FNumericProperty* NumericProperty = CastField<FNumericProperty>(Property))
		{
			if (NumericProperty->IsInteger())
			{
				// JSON numbers are commonly represented as doubles; stringify 64-bit values
				// so IDs and bitmasks above 2^53 remain lossless.
				const FString NumberString = ExportValueToString(Property, ValuePtr, OwnerObject);
				if (Property->GetElementSize() >= sizeof(int64))
				{
					return MakeShared<FJsonValueString>(NumberString);
				}
				return MakeShared<FJsonValueNumber>(FCString::Atod(*NumberString));
			}

			return MakeShared<FJsonValueNumber>(NumericProperty->GetFloatingPointPropertyValue(ValuePtr));
		}

		if (const FStrProperty* StrProperty = CastField<FStrProperty>(Property))
		{
			return MakeShared<FJsonValueString>(StrProperty->GetPropertyValue(ValuePtr));
		}

		if (const FNameProperty* NameProperty = CastField<FNameProperty>(Property))
		{
			return MakeShared<FJsonValueString>(NameProperty->GetPropertyValue(ValuePtr).ToString());
		}

		if (const FTextProperty* TextProperty = CastField<FTextProperty>(Property))
		{
			return MakeShared<FJsonValueString>(TextProperty->GetPropertyValue(ValuePtr).ToString());
		}

		if (const FClassProperty* ClassProperty = CastField<FClassProperty>(Property))
		{
			const UClass* ClassValue = Cast<UClass>(ClassProperty->GetObjectPropertyValue(ValuePtr));
			return ClassValue ? MakeShared<FJsonValueString>(ClassValue->GetPathName()) : MakeNullValue();
		}

		if (const FSoftClassProperty* SoftClassProperty = CastField<FSoftClassProperty>(Property))
		{
			const FSoftObjectPtr SoftObjectPtr = SoftClassProperty->GetPropertyValue(ValuePtr);
			const FString AssetPath = SoftObjectPtr.ToSoftObjectPath().ToString();
			return AssetPath.IsEmpty() ? MakeNullValue() : MakeShared<FJsonValueString>(AssetPath);
		}

		if (const FSoftObjectProperty* SoftObjectProperty = CastField<FSoftObjectProperty>(Property))
		{
			const FSoftObjectPtr SoftObjectPtr = SoftObjectProperty->GetPropertyValue(ValuePtr);
			const FString AssetPath = SoftObjectPtr.ToSoftObjectPath().ToString();
			return AssetPath.IsEmpty() ? MakeNullValue() : MakeShared<FJsonValueString>(AssetPath);
		}

		if (const FObjectPropertyBase* ObjectProperty = CastField<FObjectPropertyBase>(Property))
		{
			UObject* ObjectValue = ObjectProperty->GetObjectPropertyValue(ValuePtr);
			if (!ObjectValue)
			{
				return MakeNullValue();
			}

			if (ShouldInlineObject(Property) && Depth < MaxInlineDepth)
			{
				return MakeShared<FJsonValueObject>(BuildExportObject(ObjectValue, ActiveObjects, Depth + 1));
			}

			return MakeShared<FJsonValueString>(GetObjectReferenceString(ObjectValue));
		}

		if (const FStructProperty* StructProperty = CastField<FStructProperty>(Property))
		{
			if (ShouldExportStructAsString(StructProperty->Struct))
			{
				return MakeShared<FJsonValueString>(ExportValueToString(StructProperty, ValuePtr, OwnerObject));
			}

			TSharedRef<FJsonObject> StructJson = MakeShared<FJsonObject>();
			SerializeStructProperties(StructProperty->Struct, ValuePtr, OwnerObject, StructJson, ActiveObjects, Depth + 1);
			return MakeShared<FJsonValueObject>(StructJson);
		}

		if (const FArrayProperty* ArrayProperty = CastField<FArrayProperty>(Property))
		{
			FScriptArrayHelper ArrayHelper(ArrayProperty, ValuePtr);
			TArray<TSharedPtr<FJsonValue>> ArrayValues;
			ArrayValues.Reserve(ArrayHelper.Num());

			for (int32 Index = 0; Index < ArrayHelper.Num(); ++Index)
			{
				ArrayValues.Add(SerializePropertyValue(ArrayProperty->Inner, ArrayHelper.GetRawPtr(Index), OwnerObject, ActiveObjects, Depth + 1));
			}

			return MakeShared<FJsonValueArray>(ArrayValues);
		}

		if (const FSetProperty* SetProperty = CastField<FSetProperty>(Property))
		{
			FScriptSetHelper SetHelper(SetProperty, ValuePtr);
			TArray<TSharedPtr<FJsonValue>> SetValues;

			for (int32 Index = 0; Index < SetHelper.GetMaxIndex(); ++Index)
			{
				if (!SetHelper.IsValidIndex(Index))
				{
					continue;
				}

				SetValues.Add(SerializePropertyValue(SetProperty->ElementProp, SetHelper.GetElementPtr(Index), OwnerObject, ActiveObjects, Depth + 1));
			}

			return MakeShared<FJsonValueArray>(SetValues);
		}

		if (const FMapProperty* MapProperty = CastField<FMapProperty>(Property))
		{
			FScriptMapHelper MapHelper(MapProperty, ValuePtr);
			TSharedRef<FJsonObject> MapObject = MakeShared<FJsonObject>();

			for (int32 Index = 0; Index < MapHelper.GetMaxIndex(); ++Index)
			{
				if (!MapHelper.IsValidIndex(Index))
				{
					continue;
				}

				const FString KeyString = ExportValueToString(MapProperty->KeyProp, MapHelper.GetKeyPtr(Index), OwnerObject);
				MapObject->SetField(KeyString, SerializePropertyValue(MapProperty->ValueProp, MapHelper.GetValuePtr(Index), OwnerObject, ActiveObjects, Depth + 1));
			}

			return MakeShared<FJsonValueObject>(MapObject);
		}

		return MakeShared<FJsonValueString>(ExportValueToString(Property, ValuePtr, OwnerObject));
	}

	static void SerializeStructProperties(const UStruct* StructDefinition, const void* StructValue, const UObject* OwnerObject, const TSharedRef<FJsonObject>& OutObject, TSet<const UObject*>& ActiveObjects, int32 Depth)
	{
		if (!StructDefinition || !StructValue)
		{
			return;
		}

		for (TFieldIterator<FProperty> PropertyIt(StructDefinition, EFieldIterationFlags::IncludeSuper); PropertyIt; ++PropertyIt)
		{
			const FProperty* Property = *PropertyIt;
			if (!Property || Property->HasAnyPropertyFlags(CPF_Transient | CPF_Deprecated | CPF_SkipSerialization | CPF_TextExportTransient))
			{
				continue;
			}


			if (Property->ArrayDim > 1 && !Property->IsA<FArrayProperty>())
			{
				TArray<TSharedPtr<FJsonValue>> FixedArrayValues;
				FixedArrayValues.Reserve(Property->ArrayDim);

				for (int32 ArrayIndex = 0; ArrayIndex < Property->ArrayDim; ++ArrayIndex)
				{
					const void* ElementPtr = Property->ContainerPtrToValuePtr<void>(StructValue, ArrayIndex);
					FixedArrayValues.Add(SerializePropertyValue(Property, ElementPtr, OwnerObject, ActiveObjects, Depth + 1));
				}

				OutObject->SetArrayField(Property->GetName(), FixedArrayValues);
				continue;
			}

			const void* PropertyValuePtr = Property->ContainerPtrToValuePtr<void>(StructValue);
			OutObject->SetField(Property->GetName(), SerializePropertyValue(Property, PropertyValuePtr, OwnerObject, ActiveObjects, Depth + 1));
		}
	}

	static TSharedPtr<FJsonObject> BuildExportObject(const UObject* Object, TSet<const UObject*>& ActiveObjects, int32 Depth)
	{
		TSharedRef<FJsonObject> JsonObject = MakeShared<FJsonObject>();

		if (!Object)
		{
			JsonObject->SetBoolField(TEXT("_isNull"), true);
			return JsonObject;
		}

		if (ActiveObjects.Contains(Object))
		{
			JsonObject->SetStringField(TEXT("$ref"), GetObjectReferenceString(Object));
			return JsonObject;
		}

		ActiveObjects.Add(Object);

		JsonObject->SetStringField(TEXT("_class"), Object->GetClass()->GetPathName());
		JsonObject->SetStringField(TEXT("_name"), Object->GetName());
		JsonObject->SetStringField(TEXT("_objectPath"), Object->GetPathName());

		if (const UPrimaryDataAsset* PrimaryDataAsset = Cast<UPrimaryDataAsset>(Object))
		{
			JsonObject->SetStringField(TEXT("_primaryAssetId"), PrimaryDataAsset->GetPrimaryAssetId().ToString());
		}

		if (Depth >= MaxInlineDepth)
		{
			JsonObject->SetBoolField(TEXT("_maxDepthReached"), true);
			ActiveObjects.Remove(Object);
			return JsonObject;
		}

		TSharedRef<FJsonObject> PropertiesObject = MakeShared<FJsonObject>();
		SerializeStructProperties(Object->GetClass(), Object, Object, PropertiesObject, ActiveObjects, Depth + 1);
		JsonObject->SetObjectField(TEXT("Properties"), PropertiesObject);

		ActiveObjects.Remove(Object);
		return JsonObject;
	}

	template <typename PrintPolicy>
	static bool WriteJsonString(const TSharedRef<FJsonObject>& JsonObject, FString& OutJson)
	{
		TSharedRef<TJsonWriter<TCHAR, PrintPolicy>> Writer = TJsonWriterFactory<TCHAR, PrintPolicy>::Create(&OutJson);
		return FJsonSerializer::Serialize(JsonObject, Writer);
	}

	template <typename PrintPolicy>
	static bool WriteJsonString(const TArray<TSharedPtr<FJsonValue>>& JsonArray, FString& OutJson)
	{
		TSharedRef<TJsonWriter<TCHAR, PrintPolicy>> Writer = TJsonWriterFactory<TCHAR, PrintPolicy>::Create(&OutJson);
		return FJsonSerializer::Serialize(JsonArray, Writer);
	}
}

bool FAssetObjectCodec::ExportObjectToJsonString(const UObject* Object, FString& OutJson, bool bPrettyPrint, const FAssetExportOptions& InOptions)
{
	OutJson.Reset();
	if (!Object)
	{
		return false;
	}

	// 过滤在导出时现场解析：类级 meta → 全字段；否则字段级 path 白名单；都无 → 不导出
	TSet<FString> ExportPaths;
	const AssetExportFilter::EExportScope Scope =
		AssetExportFilter::ResolveExportScope(Object->GetClass(), InOptions.bOnlyAllowExportToBackendMeta, ExportPaths);
	if (Scope == AssetExportFilter::EExportScope::Skip)
	{
		return false;	// 未标任何 ExportToBackend（无类级、无字段级）→ 不属于后端导出范围
	}
	const bool bFilterByPaths = Scope == AssetExportFilter::EExportScope::Whitelist;

	TSet<const UObject*> ActiveObjects;
	const TSharedRef<FJsonObject> ExportObject = AssetJsonExporter::BuildExportObject(Object, ActiveObjects, 0).ToSharedRef();

	// 字段过滤：后置裁剪 Properties（与 DT 侧共用同一套 path 语义，嵌套字段也可精确导出）
	if (bFilterByPaths)
	{
		if (const TSharedPtr<FJsonObject> PropertiesObject = ExportObject->GetObjectField(TEXT("Properties")))
		{
			AssetExportFilter::FilterJsonObjectByPaths(ExportPaths, FString(), *PropertiesObject);
		}
	}

	// 元信息给后端是噪音（全量导出给策划核对时才有意义），由 Rule 控制，默认不输出
	if (!InOptions.bIncludeObjectMetadata)
	{
		ExportObject->RemoveField(TEXT("_class"));
		ExportObject->RemoveField(TEXT("_name"));
		ExportObject->RemoveField(TEXT("_objectPath"));
		ExportObject->RemoveField(TEXT("_primaryAssetId"));
	}

	// 顶层属性注释内联（schema 文档，独立于字段过滤/数据）
	if (InOptions.bIncludeComments)
	{
		TArray<TSharedPtr<FJsonValue>> FieldsComments;
		AssetExportFilter::CollectFieldComments(Object->GetClass(), FieldsComments);
		ExportObject->SetArrayField(TEXT("Fields"), FieldsComments);
	}

	return bPrettyPrint
		? AssetJsonExporter::WriteJsonString<TPrettyJsonPrintPolicy<TCHAR>>(ExportObject, OutJson)
		: AssetJsonExporter::WriteJsonString<TCondensedJsonPrintPolicy<TCHAR>>(ExportObject, OutJson);
}

bool FAssetObjectCodec::ImportObjectFromJsonString(UObject* Object, const FString& InJson)
{
	if (!Object || InJson.IsEmpty())
	{
		return false;
	}

	TSharedPtr<FJsonObject> Root;
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(InJson), Root) || !Root.IsValid())
	{
		return false;
	}

	const TSharedPtr<FJsonValue>* PropertiesValue = Root->Values.Find(TEXT("Properties"));
	const TSharedPtr<FJsonObject> Properties = PropertiesValue ? (*PropertiesValue)->AsObject() : nullptr;
	if (!Properties.IsValid())
	{
		return false;
	}

	// Metadata fields (_class, _objectPath, Fields, etc.) are intentionally ignored.
	return FJsonObjectConverter::JsonObjectToUStruct(
		Properties.ToSharedRef(),
		Object->GetClass(),
		Object, 0, 0);
}
