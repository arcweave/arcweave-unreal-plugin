// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

// Plugin headers
#include "ArcscriptTranspilerOutput.h"
#include "ArcweaveVariable.h"

// Engine headers
#include "CoreMinimal.h"
#include "functional"

DECLARE_LOG_CATEGORY_EXTERN(LogArcweavePlugin, Log, All);
/**
 * Runs Arcscript code through the ArcscriptTranspiler library.
 *
 * This is a plain C++ class, not a UObject: FarcweaveModule owns the only instance for the lifetime of the module,
 * so garbage collection cannot destroy it. Get it with FarcweaveModule::getArcscriptWrapper(), which returns null
 * if the transpiler library failed to load. The U prefix is kept so existing C++ code that names this class still compiles.
 */
class ARCWEAVE_API UArcscriptTranspilerWrapper
{
public:

	UArcscriptTranspilerWrapper() { };

    /**
    * Executes Arcscript code using the external library DLL.
    *
    * @param code The Arcscript code to execute.
    * @param elementId The ID of the Arcweave element parent of the script execution
    * (e.g. if you want to run a condition code, send the element id of the object from which the condition starts from).
    * @param initialVars A map of variable IDs to their initial values for the script context.
    * @param visits A map tracking the number of visits per element, used for script logic (The code may involve more than one element e.g. visit(node_name)).
    * @param onEvent Callback function invoked when an event occurs during script execution.
    * @return FArcscriptTranspilerOutput containing the result of the script execution, including output, type, variable changes, and condition result.
    * bScriptFailed is set if the script could not be run.
    */
    FArcscriptTranspilerOutput RunScript(
        const FString& code,
        const FString& elementId,
        const TMap<FString, FArcweaveVariable>& initialVars,
        const TMap<FString, int>& visits,
        std::function<void(const char*)> onEvent
    );
};
