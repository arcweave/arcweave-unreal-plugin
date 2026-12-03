#if WITH_DEV_AUTOMATION_TESTS

#include "arcweave.h"
#include "ArcscriptTranspilerOutput.h"
#include "UArcscriptTranspilerWrapper.h"

#include "Misc/AutomationTest.h"
#include "Modules/ModuleManager.h"
#include "Templates/UnrealTypeTraits.h"
#include "UObject/Object.h"
#include "UObject/UObjectGlobals.h"

// RunScript doesn't use the instance, so a collected UObject wrapper could still run scripts by luck.
// The module owns a plain C++ wrapper instead; this check fails the build if the wrapper becomes a UObject again.
static_assert(!TIsDerivedFrom<UArcscriptTranspilerWrapper, UObject>::Value,
    "UArcscriptTranspilerWrapper is owned by FarcweaveModule and must not be a UObject, which garbage collection could destroy");

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
    FArcweaveTranspilerWrapperTest,
    "Arcweave.Transpiler.WrapperSurvivesGarbageCollection",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FArcweaveTranspilerWrapperTest::RunTest(const FString& Parameters)
{
    FarcweaveModule* Module = FModuleManager::GetModulePtr<FarcweaveModule>(TEXT("arcweave"));
    if (!TestNotNull(TEXT("The Arcweave module is loaded"), Module))
    {
        return false;
    }

#if PLATFORM_WINDOWS || PLATFORM_MAC
    UArcscriptTranspilerWrapper* Wrapper = Module->getArcscriptWrapper();
    if (!TestNotNull(TEXT("The module creates the transpiler wrapper"), Wrapper))
    {
        return false;
    }

    // The wrapper used to be an unrooted UObject, so a garbage collection could destroy it while the module kept the pointer
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestTrue(TEXT("Garbage collection does not replace or clear the wrapper"), Module->getArcscriptWrapper() == Wrapper);

    FArcweaveVariable Counter;
    Counter.Id = TEXT("counter-id");
    Counter.Name = TEXT("counter");
    Counter.Type = TEXT("integer");
    Counter.Value = TEXT("1");
    Counter.DefaultValue = TEXT("1");
    Counter.bHasDefaultValue = true;
    TMap<FString, FArcweaveVariable> Vars;
    Vars.Add(Counter.Id, Counter);

    const FArcscriptTranspilerOutput Output = Module->getArcscriptWrapper()->RunScript(
        TEXT("<pre><code>counter = counter + 1</code></pre>"),
        TEXT("element-1"),
        Vars,
        TMap<FString, int>(),
        [](const char*) {});

    TestFalse(TEXT("A script runs after garbage collection"), Output.bScriptFailed);
    if (TestEqual(TEXT("The script reports one variable change"), Output.Changes.Num(), 1))
    {
        TestEqual(TEXT("The change targets the variable ID"), Output.Changes[0].Id, Counter.Id);
        TestTrue(TEXT("The change has a value"), Output.Changes[0].Value.IsValid());
        if (Output.Changes[0].Value.IsValid())
        {
            TestEqual(TEXT("The script computes the new value"), Output.Changes[0].Value->AsNumber(), 2.0);
        }
    }
#else
    AddWarning(TEXT("Interpreter execution is only supported by this plugin on Windows and macOS."));
#endif

    return true;
}

#endif
