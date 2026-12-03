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
    const FString PreviousHash = Settings->Hash;
    const bool bPreviousUseLocale = Settings->GetUseLocale();
    const FString PreviousLocale = Settings->GetLocale();
    const bool bPreviousFallback = Settings->GetFallbackToDefaultLocale();
    const FString TestDirectory = FPaths::ConvertRelativePathToFull(
        FPaths::Combine(FPaths::ProjectSavedDir(), FString::Printf(TEXT("ArcweaveLocalImportTest-%s"), *FGuid::NewGuid().ToString())));
    ON_SCOPE_EXIT
    {
        Settings->EnableReceiveMethodFromLocalJSON = bPreviousLocalJson;
        Settings->JsonDirectoryPath = PreviousJsonDirectoryPath;
        Settings->Hash = PreviousHash;
        Settings->SetUseLocale(bPreviousUseLocale);
        Settings->SetLocale(PreviousLocale);
        Settings->SetFallbackToDefaultLocale(bPreviousFallback);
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

    // Every import reports its result exactly once, after the project is announced, and a failed import keeps the
    // loaded project
    const auto TestCompletion = [&](const FString& Label, const bool bExpectedSuccess)
    {
        TestEqual(Label + TEXT(" completes once"), Listener->CompletedEvents, 1);
        TestEqual(Label + TEXT(" reports its result"), Listener->bLastSuccess, bExpectedSuccess);
        TestFalse(Label + TEXT(" has a message"), Listener->LastMessage.IsEmpty());
        TestEqual(Label + TEXT(" announces the project only on success"), Listener->ImportEvents, bExpectedSuccess ? 1 : 0);
        TestEqual(Label + TEXT(" announces the project before completing"), Listener->ImportEventsAtCompletion, bExpectedSuccess ? 1 : 0);
        TestEqual(Label + TEXT(" leaves the expected project"), Subsystem->ProjectData.Name,
            FString(bExpectedSuccess ? TEXT("Local project") : TEXT("Working project")));
        Listener->Reset();
    };
    const auto TestImport = [&](const FString& Label, const bool bReturned, const bool bExpectedSuccess)
    {
        TestEqual(Label + TEXT(" returns its result"), bReturned, bExpectedSuccess);
        TestCompletion(Label, bExpectedSuccess);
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

    AddExpectedError(TEXT("Failed to parse the HTTP Response"), EAutomationExpectedErrorFlags::Contains, 2);
    AddExpectedError(TEXT("is not a valid Arcweave project"), EAutomationExpectedErrorFlags::Contains, 3);
    TestTrue(TEXT("Invalid JSON is written"), FFileHelper::SaveStringToFile(TEXT("not JSON"), *JsonFile));
    TestImport(TEXT("Invalid JSON"), Subsystem->LoadJsonFile(), false);
    // FetchData with local JSON enabled reports through LoadJsonFile only, so no result is broadcast twice
    Subsystem->FetchData(FString(), FString());
    TestCompletion(TEXT("FetchData with invalid local JSON"), false);
    TestTrue(TEXT("An incomplete export is written"), FFileHelper::SaveStringToFile(TEXT("{\"name\":\"Incomplete\"}"), *JsonFile));
    TestImport(TEXT("An incomplete export"), Subsystem->LoadJsonFile(), false);

    TestTrue(TEXT("A valid export is written"), FFileHelper::SaveStringToFile(
        TEXT("{\"name\":\"Local project\",\"boards\":{},\"elements\":{},\"components\":{},\"variables\":{}}"), *JsonFile));
    TestImport(TEXT("A valid export"), Subsystem->LoadJsonFile(), true);
    Subsystem->ProjectData.Name = TEXT("Working project");
    Subsystem->FetchData(FString(), FString());
    TestCompletion(TEXT("FetchData with a valid local export"), true);
    return true;
}

#endif
