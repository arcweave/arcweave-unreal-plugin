// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

// Plugin includes
#include "ArcweaveComponentData.h"
#include "ArcweaveAssetData.h"
#include "ArcweaveAttributeData.h"
#include "ArcweaveCoverData.h"
#include "ArcweaveProjectData.h"
#include "ArcweaveRuntimeState.h"
#include "ArcweaveConditionData.h"
#include "ArcweaveJumpersData.h"

// Engine includes
#include "CoreMinimal.h"
#include "EngineGlobals.h"
#include "HAL/FileManager.h"
#include "Interfaces/IHttpRequest.h"
#include "Internationalization/Regex.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonSerializer.h"
#include "Subsystems/EngineSubsystem.h"


// Generated include
#include "ArcweaveSubsystem.generated.h"

struct FArcweaveAPISettings;
class UArcscriptTranspilerWrapper;
/**
 * 
 */
DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FOnArcweaveResponseReceived, const FArcweaveProjectData&, ArcweaveProjectData);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FOnArcweaveVariableChanged, const TArray<FArcweaveVariable>&, ArcweaveVariables);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FOnArcweaveArcscriptEventReceived, const FString&, EventName);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FOnArcweaveLanguageChanged, const FString&, DesiredLocale);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_TwoParams(FOnArcweaveFetchCompleted, bool, bSuccess, const FString&, Message);
DECLARE_DYNAMIC_MULTICAST_DELEGATE(FOnArcweaveStateRestored);

UCLASS()
class ARCWEAVE_API UArcweaveSubsystem : public UEngineSubsystem
{
	GENERATED_BODY()
	
public:
    void FetchDataFromAPI(FString APIToken, FString ProjectHash);

    /** Cancel the pending API import without changing the loaded project. */
    UFUNCTION(BlueprintCallable, Category = "Arcweave")
    void CancelFetch();

	/*
	 * Fetch the data from Arcweave API, or from the local JSON when that is enabled in the settings.
	 * An empty APIToken uses the configured one (see LoadArcweaveSettings).
	 */
	UFUNCTION(BlueprintCallable, Category = "Arcweave")
	void FetchData(FString APIToken, FString ProjectHash);
    /**
     * Import the first JSON file found in the configured Json Directory Path. Returns whether the import succeeded, and
     * reports every outcome once through OnArcweaveFetchCompleted. A failed import keeps the previous project.
     */
    bool LoadJsonFile();
    /*
	 * Get the Arcweave settings. APIToken is the ARCWEAVE_API_KEY environment variable when it is set, else the token saved
	 * for this user (Saved/Arcweave/APIToken.txt). In the editor only, a token an older plugin version saved in the
	 * project config, and that wasn't copied to the user file, is used last.
	 */
    UFUNCTION(BlueprintPure, Category = "Arcweave")
    FArcweaveAPISettings LoadArcweaveSettings() const;

    /*
     * Save the Arcweave API token for this user only (Saved/Arcweave/APIToken.txt, never Config/DefaultGame.ini), and the
     * project hash to the settings with SaveConfig as before. An empty token removes the saved one.
     */
    UFUNCTION(BlueprintCallable, Category = "Arcweave| Settings")
    void SaveArcweaveSettings(const FString& APIToken, const FString& ProjectHash);

    /*
     * Save Arcweave language preferences to settings
     */
    UFUNCTION(BlueprintCallable, Category = "Arcweave| Settings")
    void SaveArcweaveLanguageSettings(bool bUseLocale, bool bFallbackToDefaultLocale, const FString& CustomLocale);

    /*
     * Get Arcweave project data
     */
    UFUNCTION(BlueprintPure, Category = "Arcweave")
    FArcweaveProjectData GetArcweaveProjectData() const {return ProjectData;};

    /** Try to get the component data with the Id given for the current project data, returns true if success false otherwise */
    UFUNCTION(BlueprintCallable, Category = "Arcweave")
    bool TryGetArcweaveComponentById(FArcweaveComponentData& AWComponent, const FString& AWComponentId) const;

    /** Capture completed runtime state. Fails during imports or script callbacks; leaves State unchanged on failure. */
    UFUNCTION(BlueprintCallable, BlueprintPure = false, Category = "Arcweave|State")
    bool CaptureState(FArcweaveRuntimeState& State, FString& Error) const;

    /** Restore into matching imported content without executing scripts or broadcasting variable changes. */
    UFUNCTION(BlueprintCallable, Category = "Arcweave|State")
    bool RestoreState(const FArcweaveRuntimeState& State, FString& Error);

    /*
     * Run transpiler for the element
     * Increase visits counter for the element
     * If the element's Arcscript fails, Success is false and the content is returned as written, without evaluating
     * its Arcscript (like Arcweave Play Mode); the visit still counts
     */
    UFUNCTION(BlueprintCallable, Category = "Arcweave")
    FArcweaveElementData TranspileObject(FString ObjectId, bool& Success, bool bStripHtmlTags = true);

    /*
     * Run transpiler for the connection, labels only for now.
     * Does not change variables or visits: use UpdateVariablesFromConnection when the player picks the connection
     */
    UFUNCTION(BlueprintCallable, Category = "Arcweave")
    FArcscriptTranspilerOutput TranspileConnection(
        const FString& ConnectionId,
        const FString& ScriptData,
        const FString& OriginElementId,
        bool& Success,
        bool bStripHtmlTags,
        const FArcweaveBoardData& BoardObjRef);
    bool GetBoardForConnection(FString ConnectionId, FArcweaveConnectionsData& OutConnection, FArcweaveBoardData*& OutBoardObj);

    /*
     * Run transpiler for the condition. Does not change variables or visits
     */
    UFUNCTION(BlueprintCallable, Category = "Arcweave")
    FArcscriptTranspilerOutput TranspileCondition(const FString& ConditionId, const FString& OriginElementId, bool& Success);
    /* Given an element id, get it's board */
    bool GetBoardForObject(FString ObjectId, FArcweaveElementData& OutElement, FArcweaveBoardData*& OutBoardObj);
    /* Given a board id it will get the board object*/
    UFUNCTION(BlueprintCallable, Category = "Arcweave")
    bool GetBoard(FArcweaveBoardData& OutBoardObj, const FString& BoardId) const;
    /* Given a condition Id (e.g. if visit()) gets the corresponding branch id */
    bool GetBranchForObject(FArcweaveBranchData& OutBranch, const FString& ObjectId, const FArcweaveBoardData& InBoardObj) const;

    /*
     * Sets the current state of the variable
     * This will not change the value in the Arcweave project
     * The new value must match the variable's type, otherwise it is rejected with an error log and the variable is unchanged:
     * integer: whole number in the int32 range, e.g. "-5"; float: finite decimal number, e.g. "2.75", ".5" or "1e3";
     * boolean: "true" or "false" (lowercase); string: any text
     */
    UFUNCTION(BlueprintCallable, Category = "Arcweave")
    void SetVariable(FString Id, FString NewValue);

    UFUNCTION(BlueprintCallable, Category = "Arcweave")
    void UpdateVariablesFromConnection(const FArcweaveConnectionsData& Connection);

    /* Update the language of the boards with the specified desired locale (e.g. "en", "fr"..).
     * The language is kept by the subsystem until the project is imported again: the language saved in the settings is not changed (see SaveArcweaveLanguageSettings).
     * Returns false, without changing anything, if the project has no other locale or the desired one is not available in the project */
    UFUNCTION(BlueprintCallable, Category = "Arcweave| Languages")
    bool UpdateContentsWithLocale(const FString& DesiredLocale);
    /*
     * Check if the target is the branch
     */    
    UFUNCTION(BlueprintCallable, Category = "Arcweave")
    FGetIsTargetBranchOutput GetIsTargetBranch(const FArcweaveBoardData& BoardData,
    const FArcweaveConnectionsData& TargetConnection);

    /*
     * Get the connections data for the given connection id
     */
    UFUNCTION(BlueprintCallable, Category = "Arcweave")    
    FArcweaveConnectionsData GetConnectionsData(const FArcweaveBoardData BoardData, const FString& ConnectionId) const;

    /*
    * Text to show for the connection as an option, as in play mode: the label; for a label without text,
    * a later label with text on its path, else the title of the element it leads to through jumpers and branches,
    * else the first paragraph of that element's content, else "[ Empty element ]".
    * Empty when no branch condition on the way holds or a script fails: don't show that option.
    * Runs label code and branch conditions without changing variables or visits
    */
    UFUNCTION(BlueprintCallable, Category = "Arcweave")
    FString TranspileConnectionLabel(const FArcweaveConnectionsData& Connection, const FArcweaveBoardData& BoardData);

    /*
    * False when the element has no options, or a single one without label text.
    * Play mode continues to the next element without showing that option.
    * Runs label code and branch conditions without changing variables or visits
    */
    UFUNCTION(BlueprintCallable, Category = "Arcweave")
    bool HasOptions(const FArcweaveElementData& Element, const FArcweaveBoardData& BoardData);

public:
    
	UPROPERTY(BlueprintAssignable, Category = "Arcweave")
	FOnArcweaveResponseReceived OnArcweaveResponseReceived;

    UPROPERTY(BlueprintAssignable, Category = "Arcweave")
    FOnArcweaveVariableChanged OnArcweaveVariableChanged;

    UPROPERTY(BlueprintAssignable, Category = "Arcweave")
    FOnArcweaveArcscriptEventReceived OnArcscriptEventReceived;

    UPROPERTY(BlueprintAssignable, Category = "Arcweave| Languages")
    FOnArcweaveLanguageChanged OnArcweaveLanguageChanged;
    /**
     * Result of an import from the API or from the local JSON, broadcast once per import that isn't cancelled (see
     * CancelFetch). API failures include transport, HTTP and invalid-JSON failures; local failures include a missing
     * directory or file, a read error and invalid JSON.
     */
    UPROPERTY(BlueprintAssignable, Category = "Arcweave")
    FOnArcweaveFetchCompleted OnArcweaveFetchCompleted;

    /** The complete snapshot has been restored. Ordinary gameplay change events are not emitted. */
    UPROPERTY(BlueprintAssignable, Category = "Arcweave|State")
    FOnArcweaveStateRestored OnArcweaveStateRestored;

protected:
    //override init function
    virtual void Initialize(FSubsystemCollectionBase& Collection) override;
    virtual void Deinitialize() override;
    void LogFetchStatus(const bool& Success, const FString& Message);

private:
 
    /**
     * When Use Locale is on and Locale isn't empty in the Arcweave settings, appends the locale to ApiUrl in place
     * (e.g. "?locale=en" or "&locale=en"), plus "&fallbackContents=true" when Fallback To Default Locale is on.
     * Otherwise ApiUrl is unchanged.
     *
     * @param ApiUrl The API URL string to which the language option will be added.
     */
    void TryAddLanguageOptionToURL(FString& ApiUrl);
    /** Logs the result of an import and broadcasts it through OnArcweaveFetchCompleted. Returns bSuccess. */
    bool CompleteImport(bool bSuccess, const FString& Message);
	void HandleFetch(FHttpRequestPtr Request, FHttpResponsePtr Response, bool bWasSuccessful);
    FString RemoveHtmlTags(const FString& InputString);
    TArray<FArcweaveAssetData> ParseComponentAsset(const TSharedPtr<FJsonObject>& ComponentValueObject);
    TArray<FArcweaveAttributeData> ParseObjectAttributes(const TSharedPtr<FJsonObject>& MainJsonObject, const TSharedPtr<FJsonObject>& ParentValueObject);
    void ParseAttributeValue(const TSharedPtr<FJsonObject>& ValueObject, FArcweaveAttributeValueData& AttributeValue);
    TArray<FArcweaveBoardData> ParseBoard(const TSharedPtr<FJsonObject>& MainJsonObject);
    TMap<FString, FArcweaveVariable> ParseVariables(const TSharedPtr<FJsonObject>& MainJsonObject);
    TArray<FArcweaveConnectionsData> ParseConnections(
        const FString& FieldName,
        const TSharedPtr<FJsonObject>& MainJsonObject,
        const TSharedPtr<FJsonObject>& BoardValueObject,
        FArcweaveBoardData& BoardObjRef);
    TArray<FArcweaveElementData> ParseElements(const TSharedPtr<FJsonObject>& MainJsonObject, const TSharedPtr<FJsonObject>& BoardValueObject, FArcweaveBoardData& BoardObjRef);
    TArray<FArcweaveBranchData> ParseBranches(const TSharedPtr<FJsonObject>& MainJsonObject, const TSharedPtr<FJsonObject>& BoardValueObject, FArcweaveBoardData& OutBoardObj);
    TArray<FArcweaveJumpersData> ParseJumpers(const TSharedPtr<FJsonObject>& MainJsonObject, const TSharedPtr<FJsonObject>& BoardValueObject, FArcweaveBoardData& OutBoardObj);
    FArcweaveConditionData ParseConditionData(const TSharedPtr<FJsonObject>& MainJsonObject, const TSharedPtr<FJsonObject>& ConditionsObject, const FString& ConditionName, FArcweaveBoardData& OutBoardObj);
    FArcweaveConditionData ParseConditionById(const TSharedPtr<FJsonObject>& MainJsonObject, const FString& ConditionId);
    TMap<FString, int> InitVisits(const TSharedPtr<FJsonObject>& MainJsonObject);
    TArray<FString> ParseComponentIds(const TSharedPtr<FJsonObject>& ElementValueObject);
    TMap<FString, FArcweaveComponentData> ParseAllComponents(const TSharedPtr<FJsonObject>& MainJsonObject);
    TArray<FArcweaveConditionData> ParseAllConditions(const TSharedPtr<FJsonObject>& MainJsonObject);
    TArray<FArcweaveConnectionsData> ParseAllConnections(const TSharedPtr<FJsonObject>& MainJsonObject);
    FArcweaveCoverData ParseCoverData(const TSharedPtr<FJsonObject>& CoverValueObject);
    /** Looks for the locales configuration in the project and try to parse it */
    TArray<FArcweaveLocaleData> ParseProjectLocales(const TSharedPtr<FJsonObject>& MainJsonObject);
    FArcweaveContents ParseAllContents(const TSharedPtr<FJsonObject>& MainJsonObject);
    bool ParseResponse(const FString& ResponseString);
    /** Returns the starting element id if it is an element of an imported board, otherwise logs why and returns an empty string */
    FString ValidateStartingElement(const TSharedPtr<FJsonObject>& MainJsonObject, const FString& StartingElementId) const;
    void OnEventCallback(const char* EventName);
    /* Without bShouldUpdateVariables the script's variable changes and events (e.g. resetVisits) are not applied */
    FArcscriptTranspilerOutput RunTranspiler(const FString& NodeCode, const FString& OriginElementId,
        const TMap<FString, FArcweaveVariable>& InitialVars, const TMap<FString, int>& Visits, bool bShouldUpdateVariables = true);
    void UpdateVariables(const FArcscriptTranspilerOutput& Output);
    FArcweaveElementData ExtractElementData(const TSharedPtr<FJsonObject>& MainJsonObject, const FString& ElementId, FArcweaveBoardData& BoardObjRef);
    void EvaluateCondition(const FArcweaveConditionData& Condition, const FString& OriginElementId,
        FArcscriptTranspilerOutput& TranspilerOutput);
    FArcweaveConnectionsData TryGetNExtConnectionData(const FArcweaveBoardData& BoardData, const FArcweaveBranchData& Branch, const FArcweaveConditionData* FiredConditionData);
    void LogTranspilerOutput(const FArcscriptTranspilerOutput& TranspilerOutput);
    bool GetBoardObjectForElement(FString ConditionId, FArcweaveConditionData& OutConditionData, FArcweaveBoardData*& OutBoardObj);
    /* Keeps the label raw if it contains arcscript code (transpiled later), otherwise strips the html tags */
    FString ProcessConnectionLabel(const FString& RawLabel);
    
#pragma region Locale Management
public:
    /** Return true if the project has more than one language/locale and their translated contents, so the language can be changed at runtime */
    UFUNCTION(BlueprintPure, Category = "Arcweave")
    bool HasLocales() const;

    private:
    /** True when the texts are stored in "contents" (an export with its locales) and not on the objects. It can be true even if there is only a single locale */
    bool HasLocalizedContents() const;
    /* Sets title, content and output labels of the element (or of the copy of it kept by a jumper) in the given locale.
     * Used for both elements and jumpers so they can't drift apart */
    void ApplyLocaleToElement(FArcweaveElementData& Element, const FString& Locale, bool bFallbackToDefaultLanguage);
    /* Finds the project locale matching the given one (ignoring the case, e.g. "FR" resolves to the project locale "fr").
     * Returns false if the project has no such locale */
    bool TryResolveProjectLocale(FString& OutProjectLocale, const FString& Locale) const;
    /* The locale of the project that has no base (e.g. "en"): the one used when no other locale is requested or available */
    FString GetDefaultProjectLocale() const;
    /* Comma separated list of the project locales, for the log messages */
    FString GetProjectLocalesAsString() const;
    /* Logs once per import if the locale set in the Arcweave settings is not available in the project */
    void ReportUnavailableConfiguredLocale() const;
    /* Given a locale iso, will look for the corresponding fallback locale*/
    FString GetFallbackLanguageForLocale(const FString& Locale) const;
    /* Returns the translation of the field (e.g. "title", "label") of the content for the locale, or an empty string if none is found.
     * Missing labels and names are not logged since they are empty in many projects */
    FString GetTranslatedContent(const FString& ContentKey, const FString& FieldName, const FString& CurrentLocale, bool ShouldFallback /*= true*/) const;
    /* Tries to find a fallback translation for the specified content and locale, walking the locale bases (e.g. it -> fr -> en).
     * Returns false if no locale has the field */
    bool TryToFindFallbackTranslation(FString& OutTranslation, const struct FArcweaveContent& Content, const FString& FieldName, const FString& CurrentLocale) const;
    // Helper function to get desired locale and fallback flag from ArcweaveSettings
    void GetLanguageSettings(FString& OutDesiredLocale, bool& OutFallbackToDefaultLanguage);
#pragma endregion

    /* Increment visit counter for the given element id*/
    void IncrementVisits(const FString& ElementId);
    void ResetVisits();
    /** Check if ContentToTest contains code that needs transpiling */
    bool ContainsCodePattern(const FString& ContentToTest) const;
    /**
     * Follow the connection through branches and jumpers to the element it leads to.
     * OutLabel gets the last label text on the way. False when no branch condition holds
     */
    bool ResolveConnectionPath(const FArcweaveConnectionsData& Connection, const FArcweaveBoardData& BoardData,
        const FString& OriginElementId, bool bEvaluateLabel, FString& OutLabel, FArcweaveElementData& OutTarget);
    /** Evaluate the branch's conditions for the element the path started from. Blank conditions are never satisfied.
     * With bOutConditionFailed, a condition that fails to run stops the branch without an output and sets it */
    FGetIsTargetBranchOutput EvaluateBranch(const FArcweaveBoardData& BoardData, const FString& BranchId,
        const FString& OriginElementId, bool* bOutConditionFailed = nullptr);
    /** Label text without HTML, running its code without changing variables. False when its script fails */
    bool GetLabelText(const FString& Label, const FString& OriginElementId, FString& OutText);
    /** Option text for an element when its connection has no label, as in play mode */
    FString GetElementOptionText(const FArcweaveElementData& Element);

    UFUNCTION(BlueprintCallable, Category = "Arcweave | Debug")
    void PrintBranchData(const FArcweaveBranchData &InData);

private:
    friend class FArcweaveAttributeTypesTest;
    friend class FArcweaveComponentBoardVariablesTest;
    friend class FArcweaveConnectionLabelFallbackTest;
    friend class FArcweaveConnectionLabelTest;
    friend class FArcweaveImportFailuresTest;
    friend class FArcweaveLocalImportCompletionTest;
    friend class FArcweaveLocalesTest;
    friend class FArcweaveRuntimeStateTest;
    friend class FArcweaveStartingElementTest;

    bool CanAccessRuntimeState(FString& Error) const;

    FString ProjectFingerprint;
    bool bIsRunningScript = false;

    FHttpRequestPtr ActiveFetchRequest;

    UPROPERTY()
    FArcweaveProjectData ProjectData = FArcweaveProjectData();
    UPROPERTY()
    FArcweaveBoardData BoardObj = FArcweaveBoardData();

};
