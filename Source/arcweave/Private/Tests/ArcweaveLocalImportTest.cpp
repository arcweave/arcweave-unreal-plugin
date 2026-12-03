#include "ArcweaveLocalImportTestTypes.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "ArcweaveSettings.h"
#include "arcweave.h"
#include "HAL/FileManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"

namespace
{
    // Changes a local import setting in memory only. The previous value, or its absence, and the settings object are
    // restored when the test ends
    struct FScopedLocalImportSetting
    {
        explicit FScopedLocalImportSetting(const TCHAR* InKey)
            : Key(InKey)
        {
            bHadValue = GConfig->GetString(ARCWEAVE_SETTINGS_SECTION, Key, PreviousValue, GGameIni);
        }

        ~FScopedLocalImportSetting()
        {
            if (bHadValue)
            {
                GConfig->SetString(ARCWEAVE_SETTINGS_SECTION, Key, *PreviousValue, GGameIni);
            }
            else
            {
                GConfig->RemoveKey(ARCWEAVE_SETTINGS_SECTION, Key, GGameIni);
            }
        }

        void Set(const FString& Value) const
        {
            GConfig->SetString(ARCWEAVE_SETTINGS_SECTION, Key, *Value, GGameIni);
        }

        const TCHAR* Key;
        FString PreviousValue;
        bool bHadValue = false;
    };
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FArcweaveLocalImportCompletionTest, "Arcweave.Project.LocalImportCompletion",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FArcweaveLocalImportCompletionTest::RunTest(const FString& Parameters)
{
    UArcweaveSettings* Settings = GetMutableDefault<UArcweaveSettings>();
    if (!TestNotNull(TEXT("Config"), GConfig) || !TestNotNull(TEXT("Settings"), Settings))
    {
        return false;
    }

    // LoadJsonFile reloads the settings object from the config, so its values are restored after the config
    const bool bPreviousLocalJson = Settings->EnableReceiveMethodFromLocalJSON;
    const FString PreviousJsonDirectoryPath = Settings->JsonDirectoryPath;
    const FString TestDirectory = FPaths::ConvertRelativePathToFull(
        FPaths::Combine(FPaths::ProjectSavedDir(), FString::Printf(TEXT("ArcweaveLocalImportTest-%s"), *FGuid::NewGuid().ToString())));
    ON_SCOPE_EXIT
    {
        Settings->EnableReceiveMethodFromLocalJSON = bPreviousLocalJson;
        Settings->JsonDirectoryPath = PreviousJsonDirectoryPath;
        IFileManager::Get().DeleteDirectory(*TestDirectory, false, true);
    };
    const FScopedLocalImportSetting LocalJson(TEXT("EnableReceiveMethodFromLocalJSON"));
    const FScopedLocalImportSetting JsonDirectoryPath(TEXT("JsonDirectoryPath"));
    LocalJson.Set(TEXT("True"));

    UArcweaveSubsystem* Subsystem = NewObject<UArcweaveSubsystem>();
    Subsystem->ProjectData.Name = TEXT("Working project");
    UArcweaveLocalImportTestListener* Listener = NewObject<UArcweaveLocalImportTestListener>();
    Subsystem->OnArcweaveFetchCompleted.AddDynamic(Listener, &UArcweaveLocalImportTestListener::HandleFetchCompleted);
    Subsystem->OnArcweaveResponseReceived.AddDynamic(Listener, &UArcweaveLocalImportTestListener::HandleProjectImported);

    // Every import reports its result exactly once, and a failed import keeps the loaded project
    const auto TestImport = [&](const FString& Label, const bool bReturned, const bool bExpectedSuccess)
    {
        TestEqual(Label + TEXT(" returns its result"), bReturned, bExpectedSuccess);
        TestEqual(Label + TEXT(" completes once"), Listener->CompletedEvents, 1);
        TestEqual(Label + TEXT(" reports its result"), Listener->bLastSuccess, bExpectedSuccess);
        TestFalse(Label + TEXT(" has a message"), Listener->LastMessage.IsEmpty());
        TestEqual(Label + TEXT(" announces the project only on success"), Listener->ImportEvents, bExpectedSuccess ? 1 : 0);
        if (!bExpectedSuccess)
        {
            TestEqual(Label + TEXT(" keeps the loaded project"), Subsystem->ProjectData.Name, FString(TEXT("Working project")));
        }
        Listener->Reset();
    };

    AddExpectedError(TEXT("The local JSON directory path is empty"), EAutomationExpectedErrorFlags::Contains, 1);
    JsonDirectoryPath.Set(FString());
    TestImport(TEXT("An empty directory path"), Subsystem->LoadJsonFile(), false);

    AddExpectedError(TEXT("No JSON file was found"), EAutomationExpectedErrorFlags::Contains, 2);
    JsonDirectoryPath.Set(TestDirectory);
    TestImport(TEXT("A missing directory"), Subsystem->LoadJsonFile(), false);
    const FString JsonFile = FPaths::Combine(TestDirectory, TEXT("Export.json"));
    TestTrue(TEXT("A file that isn't JSON is written"), FFileHelper::SaveStringToFile(TEXT("not JSON"), *FPaths::Combine(TestDirectory, TEXT("Notes.txt"))));
    TestImport(TEXT("A directory without a JSON file"), Subsystem->LoadJsonFile(), false);

    AddExpectedError(TEXT("Failed to parse the HTTP Response"), EAutomationExpectedErrorFlags::Contains, 1);
    AddExpectedError(TEXT("is not a valid Arcweave project"), EAutomationExpectedErrorFlags::Contains, 2);
    TestTrue(TEXT("Invalid JSON is written"), FFileHelper::SaveStringToFile(TEXT("not JSON"), *JsonFile));
    TestImport(TEXT("Invalid JSON"), Subsystem->LoadJsonFile(), false);
    TestTrue(TEXT("An incomplete export is written"), FFileHelper::SaveStringToFile(TEXT("{\"name\":\"Incomplete\"}"), *JsonFile));
    TestImport(TEXT("An incomplete export"), Subsystem->LoadJsonFile(), false);

    TestTrue(TEXT("A valid export is written"), FFileHelper::SaveStringToFile(
        TEXT("{\"name\":\"Local project\",\"boards\":{},\"elements\":{},\"components\":{},\"variables\":{}}"), *JsonFile));
    TestImport(TEXT("A valid export"), Subsystem->LoadJsonFile(), true);
    TestEqual(TEXT("A valid export replaces the project"), Subsystem->ProjectData.Name, FString(TEXT("Local project")));

    // FetchData with local JSON enabled reports through LoadJsonFile only, so the result is not broadcast twice
    Subsystem->ProjectData.Name = TEXT("Working project");
    Subsystem->FetchData(FString(), FString());
    TestEqual(TEXT("FetchData from local JSON completes once"), Listener->CompletedEvents, 1);
    TestTrue(TEXT("FetchData from local JSON reports success"), Listener->bLastSuccess);
    TestEqual(TEXT("FetchData from local JSON imports the project"), Subsystem->ProjectData.Name, FString(TEXT("Local project")));
    return true;
}

#endif
