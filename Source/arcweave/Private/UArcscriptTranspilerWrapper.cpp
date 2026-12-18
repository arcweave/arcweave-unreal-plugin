// Fill out your copyright notice in the Description page of Project Settings.

// File header
#include "UArcscriptTranspilerWrapper.h"

#include "Misc/ScopeExit.h"

#include <string>

THIRD_PARTY_INCLUDES_START
#include "ArcscriptTranspiler.h"
#include "ArcweaveVariable.h"
THIRD_PARTY_INCLUDES_END

#ifdef _WIN64
#define strdup _strdup
#endif

DEFINE_LOG_CATEGORY(LogArcweavePlugin);
using namespace Arcweave;

FArcscriptTranspilerOutput UArcscriptTranspilerWrapper::RunScript(const FString& code, const FString& elementId, const TMap<FString, FArcweaveVariable>& initialVars, const TMap<FString, int>& visits, std::function<void(const char*)> onEvent) {
	size_t varLength = initialVars.Num();
	size_t visitsLength = visits.Num();
	const char* dllCode = strdup(TCHAR_TO_UTF8(*code));
	const char* dllElId = strdup(TCHAR_TO_UTF8(*elementId));

    // Transform Unreal variable objects to DLL accepted objects
	// Value-initialized, so the optional strings are null unless set below
	UVariable* dllVars = new UVariable[varLength]();
	UVisit* dllVisits = new UVisit[visitsLength]();
	UTranspilerOutput* dllResult = nullptr;

	// Free everything on every return, including when the script fails
	ON_SCOPE_EXIT
	{
		free((char*)dllCode);
		free((char*)dllElId);
		for (size_t j = 0; j < varLength; j++) {
			free((char*)dllVars[j].id);
			free((char*)dllVars[j].name);
			free((char*)dllVars[j].scope);
			if (dllVars[j].type == VariableType::AW_STRING) {
				free((char*)dllVars[j].string_val);
				free((char*)dllVars[j].default_string_val);
			}
		}
		delete[] dllVars;
		for (size_t j = 0; j < visitsLength; j++) {
			free((char*)dllVisits[j].elId);
		}
		delete[] dllVisits;
		if (dllResult != nullptr) {
			deallocateOutput(dllResult);
		}
	};

	size_t i = 0;
	for (auto& var : initialVars) {
		dllVars[i].id = strdup(TCHAR_TO_UTF8(*var.Value.Id));
		dllVars[i].name = strdup(TCHAR_TO_UTF8(*var.Value.Name));

        if (!var.Value.Scope.IsEmpty()) {
            dllVars[i].scope = strdup(TCHAR_TO_UTF8(*var.Value.Scope));
        }
		else {
			dllVars[i].scope = nullptr;
		}

		dllVars[i].type = VariableType::AW_ANY;
		dllVars[i].has_default_value = var.Value.bHasDefaultValue;

	    UE_LOG(LogArcweavePlugin, Log, TEXT("var_name: %s, var_value %s, var_type %s, scope %hs"), 
            *var.Value.Name,
            *var.Value.Value,
            *var.Value.Type,
            var.Value.Scope.IsEmpty() ? "no_scope" : TCHAR_TO_UTF8(*var.Value.Scope)
        );

		if (var.Value.Type.Equals(TEXT("string"))) {
			dllVars[i].type = VariableType::AW_STRING;
			dllVars[i].string_val = strdup(TCHAR_TO_UTF8(*(var.Value.Value)));
			if (var.Value.bHasDefaultValue) {
				dllVars[i].default_string_val = strdup(TCHAR_TO_UTF8(*(var.Value.DefaultValue)));
			}
		}
		else if (var.Value.Type.Equals(TEXT("integer"))) {
			dllVars[i].type = VariableType::AW_INTEGER;
			TCHAR* EndPtr = nullptr;
			dllVars[i].int_val = FCString::Strtoi(*var.Value.Value, &EndPtr, 10);
			dllVars[i].default_int_val = FCString::Strtoi(*var.Value.DefaultValue, &EndPtr, 10);
		}
	    // here we consider float as double
	    // because in UVariableChange there is no float possibility
	    // we will consider every float from the Arcweave platform as double from now on
		else if (var.Value.Type.Equals(TEXT("float"))) {
			dllVars[i].type = VariableType::AW_DOUBLE;
			dllVars[i].double_val = FCString::Atod(*var.Value.Value);
			dllVars[i].default_double_val = FCString::Atod(*var.Value.DefaultValue);
		}
		else if (var.Value.Type.Equals(TEXT("boolean"))) {
			dllVars[i].type = VariableType::AW_BOOLEAN;
			dllVars[i].bool_val = (var.Value.Value == FString("true")) ? true : false;
			dllVars[i].default_bool_val = var.Value.DefaultValue == FString("true");
        }
        i++;
    }

    i = 0;
    for (auto& visit : visits) {
        dllVisits[i].elId = strdup(TCHAR_TO_UTF8(*visit.Key));
        dllVisits[i].visits = visit.Value;
        i++;
    }

    try {
        dllResult = runScriptExport(dllCode, dllElId, dllVars, varLength, dllVisits, visitsLength, onEvent);
    }
    catch (Arcweave::ParseErrorException& e) {
        UE_LOG(LogArcweavePlugin, Error, TEXT("ParseErrorException %s"), *FString(e.what()));
        FArcscriptTranspilerOutput Failed;
        Failed.bScriptFailed = true;
        return Failed;
    }
    catch (Arcweave::RuntimeErrorException& e) {
        UE_LOG(LogArcweavePlugin, Error, TEXT("RuntimeErrorException %s"), *FString(e.what()));
        FArcscriptTranspilerOutput Failed;
        Failed.bScriptFailed = true;
        return Failed;
    }
    catch (std::exception& e) {
        UE_LOG(LogArcweavePlugin, Error, TEXT("%s"), *FString(e.what()));
        FArcscriptTranspilerOutput Failed;
        Failed.bScriptFailed = true;
        return Failed;
    }
    // The only catch-all around the transpiler: callers rely on bScriptFailed instead of catching
    catch (...) {
        UE_LOG(LogArcweavePlugin, Error, TEXT("The Arcscript transpiler threw an unknown exception"));
        FArcscriptTranspilerOutput Failed;
        Failed.bScriptFailed = true;
        return Failed;
    }

    if (dllResult == nullptr) {
        UE_LOG(LogArcweavePlugin, Error, TEXT("ArcscriptTranspiler returned no result"));
        FArcscriptTranspilerOutput Failed;
        Failed.bScriptFailed = true;
        return Failed;
    }

    FArcscriptTranspilerOutput result;
    result.Output = FString(UTF8_TO_TCHAR(dllResult->output));
    result.ConditionResult = dllResult->conditionResult;
    if (dllResult->type == Arcweave::InputType::CONDITION) {
        result.Type = FArcscriptInputType::CONDITION;
    }
    else {
        result.Type = FArcscriptInputType::SCRIPT;
    }

    for (i = 0; i < dllResult->changesLen; i++) {
        FArcscriptVariableChange change;
        change.Id = FString(dllResult->changes[i].varId);

        switch (dllResult->changes[i].type)
        {
        case VariableType::AW_STRING:
            change.Type = "string";
            break;
        case VariableType::AW_INTEGER:
            change.Type = "integer";
            break;
        case VariableType::AW_DOUBLE:
            change.Type = "float";
            break;
        case VariableType::AW_BOOLEAN:
            change.Type = "bool";
            break;
        default:
            change.Type = "";
            break;
        }

        if (change.Type == "string") {
            change.Value = MakeShareable(new FJsonValueString(FString(UTF8_TO_TCHAR(dllResult->changes[i].string_result))));
        }
        else if (change.Type == "integer") {
            change.Value = MakeShareable(new FJsonValueNumber(dllResult->changes[i].int_result));
        }
        else if (change.Type == "float") {
            change.Value = MakeShareable(new FJsonValueNumber(dllResult->changes[i].double_result));
        }
        else if (change.Type == "bool") {
            change.Value = MakeShareable(new FJsonValueBoolean(dllResult->changes[i].bool_result));
        }
        result.Changes.Add(change);
    }

	return result;
}
