// Fill out your copyright notice in the Description page of Project Settings.

// File includes
#include "ArcweaveSubsystem.h"

// Arcweave includes
#include "Arcweave.h"
#include "ArcweaveAPISettings.h"
#include "ArcweaveBranchData.h"
#include "ArcweaveConditionData.h"
#include "ArcweaveConnectionsData.h"
#include "ArcweaveSettings.h"
#include "ArcweaveUtils.h"
#include "GetIsTargetBranchOutput.h"
#include "UArcscriptTranspilerWrapper.h"

// Engine includes
#include "Containers/StringConv.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Engine/Engine.h"
#include "GenericPlatform/GenericPlatformHttp.h"
#include "HAL/FileManager.h"
#include "Http.h"
#include "HttpModule.h"
#include "Interfaces/IHttpResponse.h"
#include "Interfaces/IPluginManager.h"
#include "Internationalization/Regex.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/SecureHash.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/JsonSerializer.h"
#include "Templates/UnrealTemplate.h"
namespace
{
// Arcscript accepts attributes on both tags, e.g. <pre attr='x'><code rem='y'>
const TCHAR* CodeBlockRegex = TEXT(R"(<pre(\s[^>]*)?><code(\s[^>]*)?>[\s\S]*?</code></pre>)");

// Code blocks as play mode removes them from a text, also with spaces between the tags
const TCHAR* CodeBlockToRemoveRegex = TEXT(R"(<pre(\s[^>]*)?>\s*<code(\s[^>]*)?>[\s\S]*?</code>\s*</pre>)");

// Line breaks in any form, e.g. <br>, <BR/> or ProseMirror's <br class="ProseMirror-trailingBreak">
const TCHAR* BreakRegex = TEXT(R"((?i)<br(\s[^>]*)?/?>)");

// Text with the matches of a pattern replaced
FString ReplacePattern(const FString& Text, const TCHAR* Pattern, const FString& Replacement)
{
    const FRegexPattern RegexPattern(Pattern);
    FRegexMatcher Matcher(RegexPattern, Text);
    FString Result;
    int32 CopyStart = 0;
    while (Matcher.FindNext())
    {
        Result += Text.Mid(CopyStart, Matcher.GetMatchBeginning() - CopyStart) + Replacement;
        CopyStart = Matcher.GetMatchEnding();
    }
    return Result + Text.Mid(CopyStart);
}

// Unicode limits used to decide which numeric references can be turned into a character
constexpr uint32 LastUnicodeCodePoint = 0x10FFFF;     // highest code point Unicode defines
constexpr uint32 FirstSurrogateCodePoint = 0xD800;    // U+D800..U+DFFF are UTF-16 surrogates, not characters
constexpr uint32 LastSurrogateCodePoint = 0xDFFF;
constexpr uint32 ReversedByteOrderMark = 0xFFFE;      // U+FFFE and U+FFFF end the BMP (the first 65536 code points) and are
constexpr uint32 LastBmpCodePoint = 0xFFFF;           // noncharacters: Unreal's UTF-32 converter replaces them with '?'

// True if the code point can be decoded to a character. Anything else (e.g. &#0;, surrogates, U+FFFE, U+FFFF)
// is left as the reference text written in the source.
bool IsDecodableCodePoint(const uint64 CodePoint)
{
    const bool bIsSurrogate = CodePoint >= FirstSurrogateCodePoint && CodePoint <= LastSurrogateCodePoint;
    const bool bIsReplacedByUnreal = CodePoint == ReversedByteOrderMark || CodePoint == LastBmpCodePoint;
    return CodePoint > 0 && CodePoint <= LastUnicodeCodePoint && !bIsSurrogate && !bIsReplacedByUnreal;
}

// Numeric character references, e.g. &#8212; or &#x2014;, except the ones in Except (e.g. "<>&", which stay escaped)
FString DecodeNumericReferences(const FString& Text, const FString& Except)
{
    // At most 6 hex or 7 decimal digits (after leading zeros): larger numbers are no characters and stay as they are
    const FRegexPattern ReferencePattern(TEXT(R"(&#([xX]0*[0-9a-fA-F]{1,6}|0*[0-9]{1,7});)"));
    FRegexMatcher Matcher(ReferencePattern, Text);
    FString Result;
    int32 CopyStart = 0;
    while (Matcher.FindNext())
    {
        const FString Number = Matcher.GetCaptureGroup(1);
        const uint64 CodePoint = Number.StartsWith(TEXT("x"), ESearchCase::IgnoreCase)
            ? FCString::Strtoui64(*Number.RightChop(1), nullptr, 16) : FCString::Strtoui64(*Number, nullptr, 10);
        FString Character;
        if (IsDecodableCodePoint(CodePoint))
        {
            const UTF32CHAR Utf32[] = {static_cast<UTF32CHAR>(CodePoint), 0};
            Character = FString(FUTF32ToTCHAR(Utf32, UE_ARRAY_COUNT(Utf32)).Get());
        }
        Result += Text.Mid(CopyStart, Matcher.GetMatchBeginning() - CopyStart);
        Result += Character.IsEmpty() || Except.Contains(Character, ESearchCase::CaseSensitive) ? Matcher.GetCaptureGroup(0) : Character;
        CopyStart = Matcher.GetMatchEnding();
    }
    return Result + Text.Mid(CopyStart);
}

// HTML entities as the characters a browser shows: numeric references and the named ones used in practice
FString DecodeHtmlEntities(const FString& Text)
{
    static const TCHAR* const NamedEntities[][2] = {
        {TEXT("&nbsp;"), TEXT(" ")}, {TEXT("&lt;"), TEXT("<")}, {TEXT("&gt;"), TEXT(">")}, {TEXT("&quot;"), TEXT("\"")},
        {TEXT("&apos;"), TEXT("'")}, {TEXT("&copy;"), TEXT("\u00A9")}, {TEXT("&reg;"), TEXT("\u00AE")},
        {TEXT("&trade;"), TEXT("\u2122")}, {TEXT("&hellip;"), TEXT("\u2026")}, {TEXT("&mdash;"), TEXT("\u2014")},
        {TEXT("&ndash;"), TEXT("\u2013")}, {TEXT("&lsquo;"), TEXT("\u2018")}, {TEXT("&rsquo;"), TEXT("\u2019")},
        {TEXT("&ldquo;"), TEXT("\u201C")}, {TEXT("&rdquo;"), TEXT("\u201D")}, {TEXT("&laquo;"), TEXT("\u00AB")},
        {TEXT("&raquo;"), TEXT("\u00BB")}, {TEXT("&euro;"), TEXT("\u20AC")},
    };
    // "&" is decoded last, from both its forms, so that "&amp;lt;" or "&#38;lt;" stay "&lt;"
    FString Result = DecodeNumericReferences(Text, TEXT("&"));
    for (const auto& Entity : NamedEntities)
    {
        Result.ReplaceInline(Entity[0], Entity[1], ESearchCase::CaseSensitive);
    }
    // A no-break space is a space here, so that text made only of it counts as empty
    Result.ReplaceInline(TEXT("\u00A0"), TEXT(" "), ESearchCase::CaseSensitive);
    return DecodeNumericReferences(Result.Replace(TEXT("&amp;"), TEXT("&"), ESearchCase::CaseSensitive), FString());
}

// Board and component mentions as their text, as play mode measures them
FString UnwrapMentions(const FString& Html)
{
    const FRegexPattern MentionPattern(TEXT(R"(<span(\s[^>]*)?\sclass="[^"]*\bmention\b[^"]*"[^>]*>([\s\S]*?)</span>)"));
    FRegexMatcher Matcher(MentionPattern, Html);
    FString Result;
    int32 CopyStart = 0;
    while (Matcher.FindNext())
    {
        Result += Html.Mid(CopyStart, Matcher.GetMatchBeginning() - CopyStart) + Matcher.GetCaptureGroup(2);
        CopyStart = Matcher.GetMatchEnding();
    }
    return Result + Html.Mid(CopyStart);
}

// A condition script as play mode runs it: the content of its first paragraph, if it starts with one, as the browser
// writes it back: quotes and other characters unescaped, but "<", ">" and "&" still escaped (Arcscript reads those)
FString GetConditionCode(const FString& Script)
{
    const FString Trimmed = Script.TrimStartAndEnd();
    const FRegexPattern ParagraphPattern(TEXT(R"((?i)^<p(\s[^>]*)?>([\s\S]*?)</p>)"));
    FRegexMatcher Matcher(ParagraphPattern, Trimmed);
    const FString Code = Matcher.FindNext() ? Matcher.GetCaptureGroup(2).TrimStartAndEnd() : Trimmed;
    return DecodeNumericReferences(Code, TEXT("<>&\u00A0")).Replace(TEXT("&quot;"), TEXT("\""), ESearchCase::CaseSensitive)
        .Replace(TEXT("&apos;"), TEXT("'"), ESearchCase::CaseSensitive);
}

// Play mode never satisfies a condition without visible text, e.g. "", "<p></p>" or "<p><br></p>".
bool IsBlankConditionScript(const FString& Script)
{
    // Only tags starting with a letter are removed: "a<b" or "a < b" are comparisons and keep the script nonblank
    const FString Text = ReplacePattern(Script, TEXT(R"(</?[a-zA-Z][^>]*>)"), FString());
    return DecodeHtmlEntities(Text).TrimStartAndEnd().IsEmpty();
}

// Object-key ordering and JSON whitespace do not change snapshot compatibility.
TSharedPtr<FJsonValue> SortProjectJson(const TSharedPtr<FJsonValue>& Value)
{
    if (Value->Type == EJson::Object)
    {
        const TSharedPtr<FJsonObject> Object = Value->AsObject();
        TArray<FString> Keys;
        for (const auto& Pair : Object->Values)
        {
            Keys.Add(FString(Pair.Key));
        }
        Keys.Sort();
        const TSharedPtr<FJsonObject> Sorted = MakeShared<FJsonObject>();
        for (const FString& Key : Keys)
        {
            Sorted->SetField(Key, SortProjectJson(Object->TryGetField(Key)));
        }
        return MakeShared<FJsonValueObject>(Sorted);
    }
    if (Value->Type == EJson::Array)
    {
        TArray<TSharedPtr<FJsonValue>> Sorted;
        for (const TSharedPtr<FJsonValue>& Item : Value->AsArray())
        {
            Sorted.Add(SortProjectJson(Item));
        }
        return MakeShared<FJsonValueArray>(Sorted);
    }
    return Value;
}

FString GetProjectFingerprint(const TSharedPtr<FJsonObject>& Project)
{
    FString Json;
    const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
        TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Json);
    FJsonSerializer::Serialize(SortProjectJson(MakeShared<FJsonValueObject>(Project))->AsObject().ToSharedRef(), Writer);
    const FTCHARToUTF8 Utf8(*Json);
    uint8 Hash[FSHA1::DigestSize];
    FSHA1::HashBuffer(Utf8.Get(), Utf8.Length(), Hash);
    return BytesToHex(Hash, UE_ARRAY_COUNT(Hash));
}

// Returns the object held by Value, or an invalid pointer if Value is null or not an object.
// Unlike AsObject(), it does not log a LogJson error on non-object values (e.g. null).
TSharedPtr<FJsonObject> TryGetJsonObject(const TSharedPtr<FJsonValue>& Value)
{
    const TSharedPtr<FJsonObject>* Object = nullptr;
    if (Value.IsValid() && Value->TryGetObject(Object) && Object)
    {
        return *Object;
    }
    return nullptr;
}

bool IsSavedVariableValueValid(const FArcweaveSavedVariable& Variable)
{
    if (Variable.Type == TEXT("string"))
    {
        return true;
    }
    if (Variable.Type == TEXT("boolean"))
    {
        return Variable.Value.Equals(TEXT("true"), ESearchCase::CaseSensitive)
            || Variable.Value.Equals(TEXT("false"), ESearchCase::CaseSensitive);
    }
    TCHAR* End = nullptr;
    if (Variable.Type == TEXT("integer"))
    {
        const int64 Value = FCString::Strtoi64(*Variable.Value, &End, 10);
        return End != *Variable.Value && *End == '\0' && Value >= MIN_int32 && Value <= MAX_int32;
    }
    if (Variable.Type == TEXT("float"))
    {
        // Require a complete decimal literal; ParseDouble also accepts inputs such as "." and "1e+".
        static const FRegexPattern FloatPattern(
            TEXT("\\A[ \t\r\n\f\v]*[+-]?(?:[0-9]+(?:\\.[0-9]*)?|\\.[0-9]+)")
            TEXT("(?:[eE][+-]?[0-9]+)?[ \t\r\n\f\v]*\\z"));
        FRegexMatcher Matcher(FloatPattern, Variable.Value);
        return Matcher.FindNext() && FMath::IsFinite(FCString::Atod(*Variable.Value));
    }
    return false;
}

bool TryNormalizeVariableValue(
    const TSharedPtr<FJsonValue>& JsonValue,
    const FString& Type,
    const bool bNormalizeNullString,
    FString& OutValue)
{
    if (!JsonValue.IsValid())
    {
        return false;
    }

    if (JsonValue->Type == EJson::Null)
    {
        if (Type == TEXT("string") && bNormalizeNullString)
        {
            OutValue.Empty();
            return true;
        }
        return false;
    }

    if (Type == TEXT("string"))
    {
        return JsonValue->TryGetString(OutValue);
    }

    if (Type == TEXT("integer"))
    {
        int32 IntegerValue = 0;
        if (JsonValue->TryGetNumber(IntegerValue))
        {
            OutValue = FString::FromInt(IntegerValue);
            return true;
        }
        return false;
    }

    if (Type == TEXT("float"))
    {
        double FloatValue = 0.0;
        if (JsonValue->TryGetNumber(FloatValue))
        {
            OutValue = FString::SanitizeFloat(FloatValue);
            return true;
        }
        return false;
    }

    if (Type == TEXT("boolean"))
    {
        bool BooleanValue = false;
        if (JsonValue->TryGetBool(BooleanValue))
        {
            OutValue = BooleanValue ? TEXT("true") : TEXT("false");
            return true;
        }
    }

    return false;
}

bool IsVariableAttribute(const FArcweaveAttributeData& Attribute)
{
    if (Attribute.Id.IsEmpty() || Attribute.CustomId.IsEmpty() || !Attribute.Value.bHasData)
    {
        return false;
    }

    return Attribute.Value.Type == EArcweaveAttributeValueDataType::Boolean
        || Attribute.Value.Type == EArcweaveAttributeValueDataType::Integer
        || Attribute.Value.Type == EArcweaveAttributeValueDataType::Float
        || (Attribute.Value.Type == EArcweaveAttributeValueDataType::String && Attribute.Value.Plain);
}

// Arcweave variables keep their type as the same string used by the Arcscript runtime.
FString GetVariableTypeName(const EArcweaveAttributeValueDataType Type)
{
    switch (Type)
    {
    case EArcweaveAttributeValueDataType::Boolean: return TEXT("boolean");
    case EArcweaveAttributeValueDataType::Integer: return TEXT("integer");
    case EArcweaveAttributeValueDataType::Float: return TEXT("float");
    case EArcweaveAttributeValueDataType::String: return TEXT("string");
    default: return FString();
    }
}

// Labels and names are optional in Arcweave (e.g. most connections have no label), so a project can
// legitimately have no content entry or translation for them: that is not worth a warning.
bool IsOptionalContentField(const FString& FieldName)
{
    return FieldName == TEXT("label") || FieldName == TEXT("name");
}

// Arcweave's own fallback (JsonFilterService::getContent) skips an empty paragraph in the rich text
// fields of elements and connections, so such a translation counts as missing and the fallback runs
bool IsEmptyTranslation(const FString& FieldName, const FString& Translation)
{
    const bool bRichTextField = FieldName == TEXT("title") || FieldName == TEXT("content") || FieldName == TEXT("label");
    return bRichTextField && Translation.TrimStartAndEnd() == TEXT("<p></p>");
}

bool TryGetUsableTranslation(FString& OutTranslation, const FArcweaveContent& Content, const FString& Locale, const FString& FieldName)
{
    return Content.GetTranslationForKey(OutTranslation, Locale, FieldName) && !IsEmptyTranslation(FieldName, OutTranslation);
}
}

void UArcweaveSubsystem::FetchDataFromAPI(FString APIToken, FString ProjectHash)
{
    CancelFetch();
    FString ApiUrl = FString::Printf(TEXT("https://arcweave.com/api/%s/unreal"), *ProjectHash);
    TryAddLanguageOptionToURL(ApiUrl);

    TSharedRef<IHttpRequest, ESPMode::ThreadSafe> Request = FHttpModule::Get().CreateRequest();
    Request->SetVerb("GET");
    Request->SetURL(ApiUrl);
    Request->SetHeader(TEXT("Authorization"), FString::Printf(TEXT("Bearer %s"), *APIToken));
    Request->SetHeader(TEXT("Accept"), TEXT("application/json"));
    Request->SetTimeout(20.0f);
    ActiveFetchRequest = Request;

    // Set the request complete callback
    Request->OnProcessRequestComplete().BindUObject(this, &UArcweaveSubsystem::HandleFetch);

    // Execute the request
    if (!Request->ProcessRequest() && ActiveFetchRequest == Request)
    {
        ActiveFetchRequest.Reset();
        CompleteImport(false, TEXT("Unable to start the Arcweave request. Please try again."));
    }
}

void UArcweaveSubsystem::CancelFetch()
{
    if (ActiveFetchRequest)
    {
        ActiveFetchRequest->OnProcessRequestComplete().Unbind();
        ActiveFetchRequest->CancelRequest();
        ActiveFetchRequest.Reset();
    }
}

void UArcweaveSubsystem::Deinitialize()
{
    CancelFetch();
    Super::Deinitialize();
}

void UArcweaveSubsystem::TryAddLanguageOptionToURL(FString& ApiUrl)
{
    const UArcweaveSettings* ArcweaveSettings = GetDefault<UArcweaveSettings>();
    if (!IsValid(ArcweaveSettings))
    {
        UE_LOG(LogArcwarePlugin, Warning, TEXT("ArcweaveSettings is not valid, cannot add language option to URL"));
        return;
    }

    const FString DefaultLocale = ArcweaveSettings->GetLocale();
    if (ArcweaveSettings->GetUseLocale() && !DefaultLocale.IsEmpty())
    {
        // Ensure the variable can be safely inserted in a URL by encoding it
        FString EscapedDefaultLocale = FGenericPlatformHttp::UrlEncode(DefaultLocale);
        // Add '?' or '&' depending on whether the URL already has query parameters
        if (!ApiUrl.Contains(TEXT("?")))
        {
            ApiUrl += FString::Printf(TEXT("?locale=%s"), *EscapedDefaultLocale);
        }
        else
        {
            ApiUrl += FString::Printf(TEXT("&locale=%s"), *EscapedDefaultLocale);
        }

        if (ArcweaveSettings->GetFallbackToDefaultLocale())
        {
            ApiUrl += TEXT("&fallbackContents=true");
        }
    }
}

void UArcweaveSubsystem::FetchData(FString APIToken, FString ProjectHash)
{
    FArcweaveAPISettings NewArcweaveAPISettings = LoadArcweaveSettings();
    if (NewArcweaveAPISettings.EnableReceiveMethodFromLocalJSON)
    {
        LoadJsonFile();
    }
    else
    {
        FetchDataFromAPI(APIToken.IsEmpty() ? NewArcweaveAPISettings.APIToken : APIToken, ProjectHash);
    }
}

bool UArcweaveSubsystem::LoadJsonFile()
{
    CancelFetch();
    const FArcweaveAPISettings ArcweaveAPISettings = LoadArcweaveSettings();

    if (ArcweaveAPISettings.JsonDirectoryPath.IsEmpty())
    {
        return CompleteImport(false, TEXT("The local JSON directory path is empty. Set Json Directory Path in the Arcweave settings. The previous project was kept."));
    }

    FString JsonRaw;
    FString DirectoryPath = FPaths::IsRelative(ArcweaveAPISettings.JsonDirectoryPath)
        ? FPaths::Combine(FPaths::ProjectDir(), ArcweaveAPISettings.JsonDirectoryPath)
        : ArcweaveAPISettings.JsonDirectoryPath;

    // Normalize the directory path
    FPaths::NormalizeDirectoryName(DirectoryPath);
    // Get the file manager instance
    IFileManager& FileManager = IFileManager::Get();
    // Find all files in the directory (assuming you want to include files in subdirectories as well)
    TArray<FString> Files;
    FileManager.FindFilesRecursive(Files, *DirectoryPath, TEXT("*.json*"), true, false, false);
    // Log the found files
    for (FString& File : Files)
    {
        // Convert the relative path to an absolute path
        File = FPaths::ConvertRelativePathToFull(File);
        FString Message = FString::Printf(TEXT("Found file: %s"), *File);
        LogFetchStatus(true, Message);
    }
    
    //always get the 0 one if there are mutiple ones
    if (Files.IsValidIndex(0) == false)
    {
        return CompleteImport(false, FString::Printf(TEXT("No JSON file was found in the %s directory. The previous project was kept."), *DirectoryPath));
    }

    if (!FFileHelper::LoadFileToString(JsonRaw, *Files[0]))
    {
        return CompleteImport(false, FString::Printf(TEXT("Failed to load the JSON file %s. The previous project was kept."), *Files[0]));
    }

    // ParseResponse validates the export before it changes the loaded project
    if (!ParseResponse(JsonRaw))
    {
        return CompleteImport(false, FString::Printf(TEXT("The JSON file %s is not a valid Arcweave project. The previous project was kept."), *Files[0]));
    }
    return CompleteImport(true, TEXT("Arcweave project imported."));
}

FArcweaveAPISettings UArcweaveSubsystem::LoadArcweaveSettings() const
{
    FArcweaveAPISettings OutSetttings = FArcweaveAPISettings();
    UArcweaveSettings* ArcweaveSettings = GetMutableDefault<UArcweaveSettings>();
    if (ArcweaveSettings)
    {
        ArcweaveSettings->ReloadConfig();

        if (GConfig)
        {
            // As before: the struct's defaults, which match the settings class, then typed config reads
            GConfig->GetBool(ARCWEAVE_SETTINGS_SECTION, TEXT("EnableReceiveMethodFromLocalJSON"), OutSetttings.EnableReceiveMethodFromLocalJSON, GGameIni);
            GConfig->GetString(ARCWEAVE_SETTINGS_SECTION, TEXT("Hash"), OutSetttings.Hash, GGameIni);
            GConfig->GetString(ARCWEAVE_SETTINGS_SECTION, TEXT("JsonDirectoryPath"), OutSetttings.JsonDirectoryPath, GGameIni);
            GConfig->GetBool(ARCWEAVE_SETTINGS_SECTION, TEXT("bUseLocale"), OutSetttings.bUseLocale, GGameIni);
            GConfig->GetString(ARCWEAVE_SETTINGS_SECTION, TEXT("Locale"), OutSetttings.Locale, GGameIni);
            GConfig->GetBool(ARCWEAVE_SETTINGS_SECTION, TEXT("bFallbackToDefaultLocale"), OutSetttings.bFallbackToDefaultLocale, GGameIni);
        }

        // The token is never read from the project config here. Never log the token itself
        OutSetttings.APIToken = UArcweaveSettings::ResolveAPIToken();

        UE_LOG(LogArcwarePlugin, Verbose, TEXT("Read EnableReceiveMethodFromLocalJSON: %d"), OutSetttings.EnableReceiveMethodFromLocalJSON);
        UE_LOG(LogArcwarePlugin, Verbose, TEXT("Read APIToken (%s)"), OutSetttings.APIToken.IsEmpty() ? TEXT("empty") : TEXT("set"));
        UE_LOG(LogArcwarePlugin, Verbose, TEXT("Read Hash: %s"), *OutSetttings.Hash);
        UE_LOG(LogArcwarePlugin, Verbose, TEXT("Read JsonDirectoryPath: %s"), *OutSetttings.JsonDirectoryPath);
        UE_LOG(LogArcwarePlugin, Verbose, TEXT("Read bUseLocale: %d"), OutSetttings.bUseLocale);
        UE_LOG(LogArcwarePlugin, Verbose, TEXT("Read Locale: %s"), *OutSetttings.Locale);
        UE_LOG(LogArcwarePlugin, Verbose, TEXT("Read bFallbackToDefaultLocale: %d"), OutSetttings.bFallbackToDefaultLocale);
    }
    return OutSetttings;
}

void UArcweaveSubsystem::SaveArcweaveSettings(const FString& APIToken, const FString& ProjectHash)
{
    if (GConfig == nullptr)
    {
        return;
    }

    UArcweaveSettings* ArcweaveSettings = GetMutableDefault<UArcweaveSettings>();
    if (ArcweaveSettings)
    {
        if (!ArcweaveSettings->SetUserAPIToken(APIToken))
        {
            // Nothing is saved, so the token and the hash stay a matching pair
            return;
        }
        ArcweaveSettings->Hash = ProjectHash;
        ArcweaveSettings->SaveConfig();
    }
}

void UArcweaveSubsystem::SaveArcweaveLanguageSettings(bool bUseLocale, bool bFallbackToDefaultLocale, const FString& CustomLocale)
{
    if (GConfig == nullptr)
    {
        return;
    }

    UArcweaveSettings* ArcweaveSettings = GetMutableDefault<UArcweaveSettings>();
    check(IsValid(ArcweaveSettings));

    ArcweaveSettings->SetUseLocale(bUseLocale);
    if (bUseLocale)
    {
        ArcweaveSettings->SetFallbackToDefaultLocale(bFallbackToDefaultLocale);
        ArcweaveSettings->SetLocale(CustomLocale);
    }

    ArcweaveSettings->SaveConfig();

}

bool UArcweaveSubsystem::GetBoardObjectForElement(FString ConditionId, FArcweaveConditionData& OutConditionData, FArcweaveBoardData*& OutBoardObj)
{
    for (auto& Board : ProjectData.Boards)
    {
        for (auto& BranchObj : Board.Branches)
        {
            if (BranchObj.IfCondition.Id == ConditionId)
            {
                OutBoardObj = &Board;
                OutConditionData = BranchObj.IfCondition;
                return true;
            }
            else if (BranchObj.ElseCondition.Id == ConditionId)
            {
                OutBoardObj = &Board;
                OutConditionData = BranchObj.ElseCondition;
                return true;
            }
            else
            {
                for (const auto& ElseIfCondition : BranchObj.ElseIfConditions)
                {
                    if (ElseIfCondition.Id == ConditionId)
                    {
                        OutBoardObj = &Board;
                        OutConditionData = ElseIfCondition;
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

bool UArcweaveSubsystem::ContainsCodePattern(const FString& ContentToTest) const
{
    const FRegexPattern CodeBlockPattern(CodeBlockRegex);
    FRegexMatcher Matcher(CodeBlockPattern, ContentToTest);

    return Matcher.FindNext();
}

void UArcweaveSubsystem::IncrementVisits(const FString& ElementId)
{
    if (ElementId.IsEmpty())
    {
        UE_LOG(LogArcwarePlugin, Error, TEXT("Cannot increment visits counter for empty object id"));
        return;
    }

    if (ProjectData.Visits.Contains(ElementId))
    {
        ProjectData.Visits[ElementId]++;
    }
    else
    {
        ProjectData.Visits.Add(ElementId, 1);
    }
}

void UArcweaveSubsystem::PrintBranchData(const FArcweaveBranchData& InData)
{
    UE_LOG(LogArcwarePlugin, Display, TEXT("------------- START DEBUG BRANCH DATA-------------"));
    UE_LOG(LogArcwarePlugin, Display, TEXT("Branch Id: %s"), *InData.Id);
    UE_LOG(LogArcwarePlugin, Display, TEXT("  IfCondition: Id=%s, Output=%s, Script=%s"),
        *InData.IfCondition.Id, *InData.IfCondition.Output, *InData.IfCondition.Script);
    UE_LOG(LogArcwarePlugin, Display, TEXT("  ElseCondition: Id=%s, Output=%s, Script=%s"),
        *InData.ElseCondition.Id, *InData.ElseCondition.Output, *InData.ElseCondition.Script);

    if (InData.ElseIfConditions.Num() > 0)
    {
        for (int32 i = 0; i < InData.ElseIfConditions.Num(); ++i)
        {
            const FArcweaveConditionData& ElseIf = InData.ElseIfConditions[i];
            UE_LOG(LogArcwarePlugin, Display, TEXT("  ElseIfCondition[%d]: Id=%s, Output=%s, Script=%s"),
                i, *ElseIf.Id, *ElseIf.Output, *ElseIf.Script);
        }
    }

    UE_LOG(LogArcwarePlugin, Display, TEXT("------------- END DEBUG BRANCH DATA-------------"));

}

FString UArcweaveSubsystem::GetFallbackLanguageForLocale(const FString& Locale) const
{
    if (ProjectData.Locales.Num() == 0)
    {
        UE_LOG(LogArcwarePlugin, Error, TEXT("No locales found in project data, cannot get fallback language for locale: %s"), *Locale);
        return FString();
    }

    for (const FArcweaveLocaleData& LocaleData : ProjectData.Locales)
    {
        if (LocaleData.Iso == Locale)
        {
            if (LocaleData.HasFallbackLanguage())
            {
                return LocaleData.Base;
            }
            else
            {
                // Expected at the end of every fallback chain (the default locale has no base)
                UE_LOG(LogArcwarePlugin, Verbose, TEXT("Locale %s does not have a fallback language defined or is the default language"), *Locale);
                return FString();
            }
        }
    }

    // Not expected: the locales are resolved with TryResolveProjectLocale before looking for translations,
    // so an unknown locale just ends the chain instead of logging once for every translated text
    UE_LOG(LogArcwarePlugin, Verbose, TEXT("Locale %s is not one of the project locales, it has no fallback language"), *Locale);

    return FString();
}

bool UArcweaveSubsystem::TryResolveProjectLocale(FString& OutProjectLocale, const FString& Locale) const
{
    for (const FArcweaveLocaleData& LocaleData : ProjectData.Locales)
    {
        if (LocaleData.Iso.Equals(Locale, ESearchCase::IgnoreCase))
        {
            // Return the locale as written in the project, the translations are indexed with it
            OutProjectLocale = LocaleData.Iso;
            return true;
        }
    }

    return false;
}

FString UArcweaveSubsystem::GetDefaultProjectLocale() const
{
    // The default language is the only one that has no base language
    for (const FArcweaveLocaleData& LocaleData : ProjectData.Locales)
    {
        if (!LocaleData.HasFallbackLanguage())
        {
            return LocaleData.Iso;
        }
    }

    return ProjectData.Locales.IsEmpty() ? FString() : ProjectData.Locales[0].Iso;
}

FString UArcweaveSubsystem::GetProjectLocalesAsString() const
{
    TArray<FString> Isos;
    for (const FArcweaveLocaleData& LocaleData : ProjectData.Locales)
    {
        Isos.Add(LocaleData.Iso);
    }
    return FString::Join(Isos, TEXT(", "));
}

void UArcweaveSubsystem::ReportUnavailableConfiguredLocale() const
{
    const UArcweaveSettings* ArcweaveSettings = GetDefault<UArcweaveSettings>();
    if (!HasLocalizedContents() || !IsValid(ArcweaveSettings) || !ArcweaveSettings->GetUseLocale())
    {
        return;
    }

    const FString ConfiguredLocale = ArcweaveSettings->GetLocale();
    // The API's "*" (all languages) and "__default__" (main language) import the main language on purpose
    if (ConfiguredLocale == TEXT("*") || ConfiguredLocale == TEXT("__default__"))
    {
        return;
    }
    FString ProjectLocale;
    if (!TryResolveProjectLocale(ProjectLocale, ConfiguredLocale))
    {
        UE_LOG(LogArcwarePlugin, Warning,
            TEXT("The locale '%s' set in the Arcweave settings is not one of the project locales (%s): using the default project locale '%s' instead."),
            *ConfiguredLocale, *GetProjectLocalesAsString(), *GetDefaultProjectLocale());
    }
}

FArcscriptTranspilerOutput UArcweaveSubsystem::TranspileCondition(const FString& ConditionId, const FString& OriginElementId, bool& Success)
{
    UE_LOG(LogArcwarePlugin, Log, TEXT("----- TranspileCondition for id: %s -----"), *ConditionId);
    Success = false;
    FArcscriptTranspilerOutput Output;
    FArcweaveConditionData ConditionData;
    FArcweaveBoardData* NewBoardObj = nullptr;

    // Rertreive condition data
    if (GetBoardObjectForElement(ConditionId, ConditionData, NewBoardObj) == false)
    {
        UE_LOG(LogArcwarePlugin, Error, TEXT("Cannot find transpile data for condition id: %s"), *ConditionId);
        return Output;
    }

    if (NewBoardObj->BoardId.IsEmpty() || ConditionData.Id.IsEmpty())
    {
        UE_LOG(LogArcwarePlugin, Error, TEXT("Cannot find transpile data for condition id: %s"), *ConditionId);
        return Output;
    }

    // Like play mode, a condition without visible text is not satisfied, and runs without its paragraph
    if (IsBlankConditionScript(ConditionData.Script))
    {
        Success = true;
        return Output;
    }
    FString ScriptModified = FString("<pre><code>") + GetConditionCode(ConditionData.Script) + FString("</code></pre>");
    // Checking a condition must not change variables or visits
    Output = RunTranspiler(ScriptModified, OriginElementId, ProjectData.CurrentVars, ProjectData.Visits, false);

    Success = !Output.bScriptFailed;

    return Output;
}

bool UArcweaveSubsystem::GetBoardForObject(FString ElementId, FArcweaveElementData& OutElement, FArcweaveBoardData*& OutBoardObj)
{
    for (auto& Board : ProjectData.Boards)
    {
        for (auto& ElementObj : Board.Elements)
        {
            if (ElementObj.Id == ElementId)
            {
                OutBoardObj = &Board;
                OutElement = ElementObj;
                return true;
            }
        }
    }
    return false;
}

bool UArcweaveSubsystem::GetBoard(FArcweaveBoardData& OutBoardObj, const FString& BoardId) const
{
    for (auto& Board : ProjectData.Boards)
    {
            if (Board.BoardId == BoardId)
            {
                OutBoardObj = Board;
                return true;
            }
    }
    return false;
}

bool UArcweaveSubsystem::GetBranchForObject(FArcweaveBranchData& OutBranch, const FString& ObjectId, const FArcweaveBoardData& InBoardObj) const
{
    for (auto& Branch : InBoardObj.Branches)
    {
        if (ObjectId == Branch.IfCondition.Id || ObjectId == Branch.ElseCondition.Id)
        {
            OutBranch = Branch;
            return true;
        }

        for (auto& ElseIfCondition : Branch.ElseIfConditions)
        {
            if (ElseIfCondition.Id == ObjectId)
            {
                OutBranch = Branch;
                return true;
            }
        }
    }

    return false;
}

void UArcweaveSubsystem::SetVariable(FString Id, FString NewValue)
{
    if (Id.IsEmpty())
    {
        UE_LOG(LogArcwarePlugin, Error, TEXT("Cannot change the variable wothout the id, exiting"));
        return;
    }
    TArray<FArcweaveVariable> ChangedVariables;
    if (ProjectData.CurrentVars.Contains(Id))
    {
        FArcweaveVariable& Variable = ProjectData.CurrentVars[Id];
        // Same rules as CaptureState/RestoreState, so a value set here can always be saved
        FArcweaveSavedVariable Candidate;
        Candidate.Type = Variable.Type;
        Candidate.Value = NewValue;
        if (!IsSavedVariableValueValid(Candidate))
        {
            UE_LOG(LogArcwarePlugin, Error, TEXT("Cannot set variable %s (id: %s, type: %s) to '%s': the value doesn't match its type, the variable is unchanged"),
                *Variable.Name, *Id, *Variable.Type, *NewValue);
            return;
        }
        Variable.Value = NewValue;
        ChangedVariables.Add(Variable);
        OnArcweaveVariableChanged.Broadcast(ChangedVariables);
    }
    else
    {
        UE_LOG(LogArcwarePlugin, Error, TEXT("Varible with id: %s, cannot be found in the project variables"), *Id);
    }
}

bool UArcweaveSubsystem::CanAccessRuntimeState(FString& Error) const
{
    if (ProjectFingerprint.IsEmpty())
    {
        Error = TEXT("Import an Arcweave project before capturing or restoring state.");
        return false;
    }
    if (ActiveFetchRequest.IsValid())
    {
        Error = TEXT("Wait for the pending Arcweave import, or cancel it, before capturing or restoring state.");
        return false;
    }
    if (bIsRunningScript)
    {
        Error = TEXT("Capture or restore state after the current Arcscript call returns, outside its callbacks.");
        return false;
    }
    Error.Empty();
    return true;
}

bool UArcweaveSubsystem::CaptureState(FArcweaveRuntimeState& State, FString& Error) const
{
    if (!CanAccessRuntimeState(Error))
    {
        return false;
    }

    FArcweaveRuntimeState Snapshot;
    Snapshot.ProjectFingerprint = ProjectFingerprint;
    Snapshot.Visits = ProjectData.Visits;
    for (const auto& Pair : ProjectData.CurrentVars)
    {
        FArcweaveSavedVariable Variable;
        Variable.Type = Pair.Value.Type;
        Variable.Value = Pair.Value.Value;
        if (!IsSavedVariableValueValid(Variable))
        {
            Error = FString::Printf(TEXT("Current variable '%s' has an invalid value and cannot be saved."), *Pair.Key);
            return false;
        }
        Snapshot.Variables.Add(Pair.Key, MoveTemp(Variable));
    }
    State = MoveTemp(Snapshot);
    return true;
}

bool UArcweaveSubsystem::RestoreState(const FArcweaveRuntimeState& State, FString& Error)
{
    if (!CanAccessRuntimeState(Error))
    {
        return false;
    }
    if (State.FormatVersion != 1)
    {
        Error = TEXT("Unsupported Arcweave state format version.");
        return false;
    }
    if (State.ProjectFingerprint != ProjectFingerprint)
    {
        Error = TEXT("This state belongs to different Arcweave project content. Import the content used when saving.");
        return false;
    }
    if (State.Variables.Num() != ProjectData.CurrentVars.Num() || State.Visits.Num() != ProjectData.Visits.Num())
    {
        Error = TEXT("The saved variables or visit counters do not match the imported project.");
        return false;
    }

    // Validate the whole snapshot before writing either map or notifying listeners.
    for (const auto& Pair : State.Variables)
    {
        const FArcweaveVariable* Variable = ProjectData.CurrentVars.Find(Pair.Key);
        if (!Variable || Variable->Type != Pair.Value.Type || !IsSavedVariableValueValid(Pair.Value))
        {
            Error = FString::Printf(TEXT("Saved variable '%s' has an unknown ID, incompatible type or invalid value."), *Pair.Key);
            return false;
        }
    }
    for (const auto& Pair : State.Visits)
    {
        if (!ProjectData.Visits.Contains(Pair.Key) || Pair.Value < 0)
        {
            Error = FString::Printf(TEXT("Saved visit counter '%s' has an unknown ID or negative value."), *Pair.Key);
            return false;
        }
    }

    for (const auto& Pair : State.Variables)
    {
        // Keep imported type, scope and authored defaults so reset()/resetAll() still work.
        ProjectData.CurrentVars[Pair.Key].Value = Pair.Value.Value;
    }
    ProjectData.Visits = State.Visits;
    OnArcweaveStateRestored.Broadcast();
    return true;
}

void UArcweaveSubsystem::EvaluateCondition(const FArcweaveConditionData& Condition, const FString& OriginElementId,
    FArcscriptTranspilerOutput& TranspilerOutput)
{
    UE_LOG(LogArcwarePlugin, Log,
        TEXT("Transpiling condition %s..."), *Condition.Id);

    bool bTranspileSucceeded = false;
    TranspilerOutput = TranspileCondition(Condition.Id, OriginElementId, bTranspileSucceeded);

    if (!bTranspileSucceeded)
    {
        TranspilerOutput.bScriptFailed = true;
        UE_LOG(LogArcwarePlugin, Error,
            TEXT("Transpile failed for condition %s"), *Condition.Id);
    }

    //log the result
    if (TranspilerOutput.ConditionResult)
    {
        UE_LOG(LogArcwarePlugin, Log,
            TEXT("Condition %s is true"), *Condition.Id);
    }
    else
    {
        UE_LOG(LogArcwarePlugin, Log,
            TEXT("Condition %s is false"), *Condition.Id);
    }
}

FArcweaveConnectionsData UArcweaveSubsystem::TryGetNExtConnectionData(const FArcweaveBoardData& BoardData,
    const FArcweaveBranchData& Branch, const FArcweaveConditionData* FiredConditionData)
{
    // An arm without a connection is valid and leads nowhere, as in play mode
    if (FiredConditionData->Output.IsEmpty())
    {
        return FArcweaveConnectionsData();
    }
    FArcweaveConnectionsData Next = GetConnectionsData(BoardData, FiredConditionData->Output);
    if (Next.Id.IsEmpty())
    {
        UE_LOG(LogArcwarePlugin, Error,
            TEXT("No connection found for branch %s → output %s"),
            *Branch.Id, *FiredConditionData->Output);
    }
    return Next;
}

FGetIsTargetBranchOutput UArcweaveSubsystem::GetIsTargetBranch(
    const FArcweaveBoardData& BoardData,
    const FArcweaveConnectionsData& TargetConnection)
{
    return EvaluateBranch(BoardData, TargetConnection.Targetid, TargetConnection.Sourceid);
}

FGetIsTargetBranchOutput UArcweaveSubsystem::EvaluateBranch(
    const FArcweaveBoardData& BoardData,
    const FString& BranchId,
    const FString& OriginElementId,
    bool* bOutConditionFailed)
{
    FGetIsTargetBranchOutput Result;
    if (bOutConditionFailed != nullptr)
    {
        *bOutConditionFailed = false;
    }
    // Blank or missing conditions are never satisfied. When the caller asks, a condition that fails to run stops
    // the branch, as in play mode; GetIsTargetBranch keeps treating it as false
    bool bFailed = false;
    const auto IsSatisfied = [this, &OriginElementId, &bFailed, bOutConditionFailed](const FArcweaveConditionData& Condition)
    {
        if (Condition.Id.IsEmpty() || IsBlankConditionScript(Condition.Script))
        {
            return false;
        }
        FArcscriptTranspilerOutput TranspilerOutput;
        EvaluateCondition(Condition, OriginElementId, TranspilerOutput);
        bFailed = bOutConditionFailed != nullptr && TranspilerOutput.bScriptFailed;
        return !TranspilerOutput.bScriptFailed && TranspilerOutput.ConditionResult;
    };

    for (const FArcweaveBranchData& Branch : BoardData.Branches)
    {
        if (Branch.Id != BranchId)
        {
            continue;
        }

        Result.IsBranch = true;
        Result.BranchData = Branch;
        const FArcweaveConditionData* FiredConditionData = nullptr;
        Result.BranchConditionResult = IsSatisfied(Branch.IfCondition);
        if (bFailed)
        {
            *bOutConditionFailed = true;
            break;
        }

        if (Result.BranchConditionResult)
        {
            FiredConditionData = &Branch.IfCondition;
            FArcweaveConnectionsData Next = TryGetNExtConnectionData(BoardData, Branch, FiredConditionData);
            if (!Next.Id.IsEmpty())
            {
                Result.BranchConnections.Add(MoveTemp(Next));
            }
            break;
        }
        else
        {
            for (const auto& ElseIf : Branch.ElseIfConditions)
            {
                if (IsSatisfied(ElseIf))
                {
                    FiredConditionData = &ElseIf;
                    break;
                }
                if (bFailed)
                {
                    break;
                }
            }
            if (bFailed)
            {
                *bOutConditionFailed = true;
                break;
            }

            if (!Branch.ElseCondition.Id.IsEmpty())
            {
                if (!FiredConditionData)
                {
                    FiredConditionData = &Branch.ElseCondition;
                }
            }

            if (FiredConditionData)
            {
                FArcweaveConnectionsData Next = TryGetNExtConnectionData(BoardData, Branch, FiredConditionData);
                if (!Next.Id.IsEmpty())
                {
                    Result.BranchConnections.Add(MoveTemp(Next));
                }
                else if (!FiredConditionData->Output.IsEmpty())
                {
                    UE_LOG(LogArcwarePlugin, Warning, TEXT("Connection ID is empty, not adding to BranchConnections"));
                }
            }
            break;
        }

    }

    return Result;
}

FArcweaveConnectionsData UArcweaveSubsystem::GetConnectionsData(const FArcweaveBoardData BoardData, const FString& ConnectionId) const
{
    FArcweaveConnectionsData Result = FArcweaveConnectionsData();
    for (const auto& Connection : BoardData.Connections)
    {
        if (Connection.Id == ConnectionId)
        {
            Result = Connection;
            break;
        }
    }
    return Result;
}

FString UArcweaveSubsystem::TranspileConnectionLabel(const FArcweaveConnectionsData& Connection, const FArcweaveBoardData& BoardData)
{
    FString Label;
    if (!GetLabelText(Connection.Label, Connection.Sourceid, Label))
    {
        // Like play mode, an option whose script fails is not shown
        return FString();
    }

    // A label with text is shown as before, if its branches and jumpers lead somewhere
    if (!Label.TrimStartAndEnd().IsEmpty())
    {
        FString PathLabel;
        FArcweaveElementData Target;
        const bool bThroughBranchOrJumper = Connection.TargetType == TEXT("branches") || Connection.TargetType == TEXT("jumpers");
        return !bThroughBranchOrJumper || ResolveConnectionPath(Connection, BoardData, Connection.Sourceid, false, PathLabel, Target)
            ? Label : FString();
    }

    // Like play mode, show a later label, else the element the connection leads to
    FString PathLabel;
    FArcweaveElementData Target;
    if (!ResolveConnectionPath(Connection, BoardData, Connection.Sourceid, false, PathLabel, Target))
    {
        return FString();
    }
    return PathLabel.IsEmpty() ? GetElementOptionText(Target) : PathLabel;
}

bool UArcweaveSubsystem::HasOptions(const FArcweaveElementData& Element, const FArcweaveBoardData& BoardData)
{
    int32 OptionCount = 0;
    bool bHasLabel = false;
    for (const FArcweaveConnectionsData& Output : Element.Outputs)
    {
        FString Label;
        FArcweaveElementData Target;
        if (ResolveConnectionPath(Output, BoardData, Element.Id, true, Label, Target))
        {
            OptionCount++;
            bHasLabel = !Label.IsEmpty();
        }
    }
    return OptionCount > 1 || (OptionCount == 1 && bHasLabel);
}

bool UArcweaveSubsystem::ResolveConnectionPath(const FArcweaveConnectionsData& Connection, const FArcweaveBoardData& BoardData,
    const FString& OriginElementId, bool bEvaluateLabel, FString& OutLabel, FArcweaveElementData& OutTarget)
{
    FArcweaveConnectionsData Current = Connection;
    TSet<FString> VisitedBranches;
    while (true)
    {
        if (bEvaluateLabel)
        {
            FString Label;
            if (!GetLabelText(Current.Label, OriginElementId, Label))
            {
                // Like play mode, an option whose script fails is not shown
                return false;
            }
            if (!Label.TrimStartAndEnd().IsEmpty())
            {
                OutLabel = Label;
            }
        }
        bEvaluateLabel = true;

        if (Current.TargetType != TEXT("branches"))
        {
            break;
        }

        // A branch reached twice on one path would lead the same way again
        bool bAlreadyVisited = false;
        VisitedBranches.Add(Current.Targetid, &bAlreadyVisited);
        if (bAlreadyVisited)
        {
            UE_LOG(LogArcwarePlugin, Warning, TEXT("Connection %s leads to a loop of branches"), *Connection.Id);
            return false;
        }

        // Conditions refer to the element the option starts from, as in play mode.
        // Like labels here, they're only checked, so they must not change state
        bool bConditionFailed = false;
        const FGetIsTargetBranchOutput Branch = EvaluateBranch(BoardData, Current.Targetid, OriginElementId, &bConditionFailed);
        if (bConditionFailed || Branch.BranchConnections.IsEmpty())
        {
            return false;
        }
        Current = Branch.BranchConnections[0];
    }

    if (Current.TargetType == TEXT("jumpers"))
    {
        for (const FArcweaveJumpersData& Jumper : BoardData.Jumpers)
        {
            if (Jumper.Id == Current.Targetid)
            {
                OutTarget = Jumper.ElementData;
                return !OutTarget.Id.IsEmpty();
            }
        }
        return false;
    }

    for (const FArcweaveElementData& Element : BoardData.Elements)
    {
        if (Element.Id == Current.Targetid)
        {
            OutTarget = Element;
            return true;
        }
    }
    FArcweaveBoardData* TargetBoard = nullptr;
    return GetBoardForObject(Current.Targetid, OutTarget, TargetBoard);
}

bool UArcweaveSubsystem::GetLabelText(const FString& Label, const FString& OriginElementId, FString& OutText)
{
    FString Text = Label;
    if (ContainsCodePattern(Label))
    {
        const FArcscriptTranspilerOutput Output = RunTranspiler(Label, OriginElementId, ProjectData.CurrentVars, ProjectData.Visits, false);
        if (Output.bScriptFailed)
        {
            return false;
        }
        Text = Output.Output;
    }
    // Stripped but not trimmed, as before; callers check for text with a trimmed copy
    OutText = RemoveHtmlTags(Text);
    return true;
}

FString UArcweaveSubsystem::GetElementOptionText(const FArcweaveElementData& Element)
{
    // Titles are imported without tags; their entities show as characters, as in play mode
    const FString Title = DecodeHtmlEntities(Element.Title).TrimStartAndEnd();
    if (!Title.IsEmpty())
    {
        return Title;
    }

    // Like play mode: the content without code, its first paragraph (even an empty one; the whole content when it has
    // none), cut to 70 characters before it is shown, then shown as text
    const FString Content = UnwrapMentions(ReplacePattern(Element.Content, CodeBlockToRemoveRegex, FString()));
    const FRegexPattern ParagraphPattern(TEXT(R"((?i)<p(\s[^>]*)?>([\s\S]*?)</p>)"));
    FRegexMatcher ParagraphMatcher(ParagraphPattern, Content);
    FString Html = ParagraphMatcher.FindNext() ? ParagraphMatcher.GetCaptureGroup(2) : Content;
    Html.TrimStartAndEndInline();
    if (Html.Len() > 74)
    {
        // A tag cut short is dropped, as a browser does; a "<" that starts no tag is text.
        // When nothing visible is left, the element is empty
        const FString Cut = ReplacePattern(Html.Left(70), TEXT(R"(<(/?[a-zA-Z][^>]*|/)?$)"), FString());
        Html = DecodeHtmlEntities(RemoveHtmlTags(Cut)).TrimStartAndEnd().IsEmpty() ? FString() : Cut + TEXT("...");
    }
    const FString Text = DecodeHtmlEntities(RemoveHtmlTags(ReplacePattern(Html, BreakRegex, TEXT(" ")))).TrimStartAndEnd();
    return Text.IsEmpty() ? FString(TEXT("[ Empty element ]")) : Text;
}

bool UArcweaveSubsystem::HasLocales() const
{
    return ProjectData.Locales.Num() > 1 && HasLocalizedContents();
}

bool UArcweaveSubsystem::HasLocalizedContents() const
{
    // An export done with option "all languages" stores the texts in "contents" even when it has a single locale
    return !ProjectData.Locales.IsEmpty() && !ProjectData.Contents.IsEmpty();
}

bool UArcweaveSubsystem::TryGetArcweaveComponentById(FArcweaveComponentData& AWComponent, const FString& AWComponentId) const
{
    if (AWComponentId.IsEmpty())
    {
        // An empty id can never match a component: skip the lookup and the "not found" warning.
        return false;
    }

    const FArcweaveComponentData* AWComponentPtr = ProjectData.ComponentsMap.Find(AWComponentId);
    if (AWComponentPtr != nullptr)
    {
        AWComponent = *AWComponentPtr;
        return true;
    }

    UE_LOG(LogArcwarePlugin, Warning, TEXT("Cannot find Arcweave component for id: %s"), *AWComponentId);
    return false;
}

FString UArcweaveSubsystem::ProcessConnectionLabel(const FString& RawLabel)
{
    if (RawLabel.IsEmpty())
    {
        return RawLabel;
    }

    // Keep raw code so it can be analysed later, otherwise html tags can be removed
    return ContainsCodePattern(RawLabel) ? RawLabel : RemoveHtmlTags(RawLabel);
}

FArcweaveElementData UArcweaveSubsystem::TranspileObject(FString ObjectId, bool& Success, bool bStripHtmlTags /*true*/)
{
    Success = false;
    FArcweaveElementData Element;
    if (ObjectId.IsEmpty())
    {
        // Usually an empty StartingElementId: the import warned about the reason
        UE_LOG(LogArcwarePlugin, Error, TEXT("TranspileObject: no element id was given. If it is the project's StartingElementId, the project has no valid starting element: set one in Arcweave and import the project again."));
        return Element;
    }

    //get the element
    FArcweaveBoardData* NewBoardObj = nullptr;
    if (GetBoardForObject(ObjectId, Element, NewBoardObj) == false)
    {
        UE_LOG(LogArcwarePlugin, Error, TEXT("Cannot find transpile data for element id: %s"), *ObjectId);
        return Element;
    }

    if (NewBoardObj->BoardId.IsEmpty() || Element.Id.IsEmpty())
    {
        UE_LOG(LogArcwarePlugin, Error, TEXT(" Cannot find transpile data for element id: %s"), *ObjectId);
        return Element;
    }
    //run the transpiler
    // The element is visited even if its script fails: it is still shown, like in Arcweave Play Mode
    IncrementVisits(Element.Id);

    FArcscriptTranspilerOutput Output = RunTranspiler(Element.Content, Element.Id, ProjectData.CurrentVars, ProjectData.Visits);
    //UE_LOG(LogArcwarePlugin, Log, TEXT("Visits counter for id: %s is: %d"), *ObjectId, NewBoardObj->Visits[ObjectId]);
    if (Output.bScriptFailed)
    {
        // Like Arcweave Play Mode: keep the content as written, without evaluating its Arcscript.
        // A failed run reports no variable changes, so none are applied.
        UE_LOG(LogArcwarePlugin, Error, TEXT("The Arcscript of element id: %s failed, returning its content unevaluated"), *Element.Id);
    }
    else
    {
        Element.Content = Output.Output;
    }
    if (bStripHtmlTags)
    {
        Element.Content = RemoveHtmlTags(Element.Content);
    }
    Success = !Output.bScriptFailed;

    return Element;
}

FArcscriptTranspilerOutput UArcweaveSubsystem::TranspileConnection(
    const FString& ConnectionId,
    const FString& ScriptData,
    const FString& OriginElementId,
    bool& Success,
    bool bStripHtmlTags,
    const FArcweaveBoardData& BoardObjRef)
{
    Success = false;
    FArcscriptTranspilerOutput Output;
    FArcweaveConnectionsData Connection;

    // Validate input parameters
    if (ConnectionId.IsEmpty())
    {
        UE_LOG(LogArcwarePlugin, Error, TEXT("TranspileConnection failed: ConnectionId is empty"));
        return Output;
    }

    if (OriginElementId.IsEmpty())
    {
        UE_LOG(LogArcwarePlugin, Error, TEXT("TranspileConnection failed: OriginElementId is empty"));
        return Output;
    }

    if (BoardObjRef.BoardId.IsEmpty())
    {
        UE_LOG(LogArcwarePlugin, Error, TEXT("TranspileConnection failed: BoardObjRef.BoardId is empty for connection id: %s"), *ConnectionId);
        return Output;
    }

    // Connections without a label are valid
    if (ScriptData.IsEmpty())
    {
        Success = true;
        return Output;
    }

    // Labels without code are plain text after import and are not valid Arcscript input
    if (!ContainsCodePattern(ScriptData))
    {
        Output.Output = bStripHtmlTags ? RemoveHtmlTags(ScriptData) : ScriptData;
        // A label without visible text, e.g. "<p></p>", is valid
        Success = true;
        return Output;
    }

    //run the transpiler
    // Rendering a label must not change state: its effects apply on selection, see UpdateVariablesFromConnection
    Output = RunTranspiler(ScriptData, OriginElementId, ProjectData.CurrentVars, ProjectData.Visits, false);
    if (bStripHtmlTags)
    {
        Output.Output = RemoveHtmlTags(Output.Output);
    }

    // Code that prints nothing is a valid label too
    Success = !Output.bScriptFailed;

    return Output;
}

bool UArcweaveSubsystem::GetBoardForConnection(FString ConnectionId, FArcweaveConnectionsData& OutConnection,
    FArcweaveBoardData*& OutBoardObj)
{
    for (auto& Board : ProjectData.Boards)
    {
        for (auto& ConnectionObj : Board.Connections)
        {
            if (ConnectionObj.Id == ConnectionId)
            {
                OutBoardObj = &Board;
                OutConnection = ConnectionObj;
                return true;
            }
        }
    }
    return false;
}

FString UArcweaveSubsystem::RemoveHtmlTags(const FString& InputString)
{
    FString CleanedString = InputString;

    // Search for the opening '<' character in the string
    int32 TagStartIndex = CleanedString.Find(TEXT("<"));

    while (TagStartIndex != INDEX_NONE)
    {
        int32 TagEndIndex = CleanedString.Find(TEXT(">"), ESearchCase::IgnoreCase, ESearchDir::FromStart, TagStartIndex);

        // If both '<' and '>' are found, remove the tag
        if (TagEndIndex != INDEX_NONE)
        {
            CleanedString.RemoveAt(TagStartIndex, TagEndIndex - TagStartIndex + 1, EAllowShrinking::Yes);
            // No need to adjust the TagStartIndex since we've just removed a segment
        }
        else
        {
            // If no matching '>' is found or the string is finished, break the loop
            break;
        }

        TagStartIndex = CleanedString.Find(TEXT("<"));
    }

    return CleanedString;
}

TArray<FArcweaveAssetData> UArcweaveSubsystem::ParseComponentAsset(const TSharedPtr<FJsonObject>& ComponentValueObject)
{
    // Parse "assets" for components as an array of asset data structs
    TArray<FArcweaveAssetData> ComponentAssets;
    const TSharedPtr<FJsonObject>* ComponentAssetsObject;
    if (ComponentValueObject->TryGetObjectField(TEXT("assets"), ComponentAssetsObject))
    {
        FArcweaveAssetData ComponentAsset;
        ComponentAsset.Cover = ParseCoverData(*ComponentAssetsObject);
        ComponentAssets.Add(ComponentAsset);
    }
    return  ComponentAssets;
}

TArray<FArcweaveAttributeData> UArcweaveSubsystem::ParseObjectAttributes(const TSharedPtr<FJsonObject>& MainJsonObject, const TSharedPtr<FJsonObject>& ParentValueObject)
{
    TArray<FArcweaveAttributeData> ObjectAttributes;
    TArray<FString> AttributesStringArray;
    const TSharedPtr<FJsonObject>* AttributesObject = nullptr;
    if (!ParentValueObject->TryGetStringArrayField(TEXT("attributes"), AttributesStringArray)
        || !MainJsonObject->TryGetObjectField(TEXT("attributes"), AttributesObject))
    {
        return ObjectAttributes;
    }

    for (const FString& AttributeId : AttributesStringArray)
    {
        const TSharedPtr<FJsonValue> AttributeJsonValue = (*AttributesObject)->TryGetField(AttributeId);
        if (!AttributeJsonValue.IsValid())
        {
            UE_LOG(LogArcwarePlugin, Warning, TEXT("Attribute %s referenced by a container was not found"), *AttributeId);
            continue;
        }

        const TSharedPtr<FJsonObject> AttributeValueObject = AttributeJsonValue->AsObject();
        if (!AttributeValueObject.IsValid())
        {
            continue;
        }

        FArcweaveAttributeData Attribute;
        Attribute.Id = AttributeId;
        AttributeValueObject->TryGetStringField(TEXT("customId"), Attribute.CustomId);
        AttributeValueObject->TryGetStringField(TEXT("cId"), Attribute.cId);
        AttributeValueObject->TryGetStringField(TEXT("name"), Attribute.Name);

        FString CTypeString;
        AttributeValueObject->TryGetStringField(TEXT("cType"), CTypeString);
        const EArcweaveAttributeDataType* FoundCType = ArcweaveUtils::TryGetAttributeDataTypeFromString(CTypeString);
        if (FoundCType == nullptr)
        {
            UE_LOG(LogArcwarePlugin, Warning, TEXT("Unknown attribute cType '%s', treating it as Undefined"), *CTypeString);
            Attribute.cType = EArcweaveAttributeDataType::Undefined;
        }
        else
        {
            Attribute.cType = *FoundCType;
        }

        const TSharedPtr<FJsonObject>* ValueObject = nullptr;
        if (AttributeValueObject->TryGetObjectField(TEXT("value"), ValueObject))
        {
            ParseAttributeValue(*ValueObject, Attribute.Value);
        }
        ObjectAttributes.Add(Attribute);
    }
    return ObjectAttributes;
}

void UArcweaveSubsystem::ParseAttributeValue(const TSharedPtr<FJsonObject>& ValueObject, FArcweaveAttributeValueData& AttributeValue)
{
    FString TypeString;
    ValueObject->TryGetStringField(TEXT("type"), TypeString);
    ValueObject->TryGetBoolField(TEXT("plain"), AttributeValue.Plain);

    const EArcweaveAttributeValueDataType* FoundType = ArcweaveUtils::TryGetAttributeValueDataTypeFromString(TypeString);
    if (FoundType == nullptr)
    {
        UE_LOG(LogArcwarePlugin, Warning, TEXT("Unknown attribute value type '%s', its data will be ignored"), *TypeString);
        AttributeValue.Type = EArcweaveAttributeValueDataType::Undefined;
        return;
    }
    AttributeValue.Type = *FoundType;

    // Arcweave exports both plain and rich text as "string", distinguished by the "plain" flag.
    if (AttributeValue.Type == EArcweaveAttributeValueDataType::String && !AttributeValue.Plain)
    {
        AttributeValue.Type = EArcweaveAttributeValueDataType::StringRichText;
    }

    switch (AttributeValue.Type)
    {
    case EArcweaveAttributeValueDataType::ComponentList:
    {
        const TArray<TSharedPtr<FJsonValue>>* ComponentIds = nullptr;
        if (ValueObject->TryGetArrayField(TEXT("data"), ComponentIds))
        {
            for (const TSharedPtr<FJsonValue>& ComponentId : *ComponentIds)
            {
                AttributeValue.ComponentIds.Add(ComponentId->AsString());
            }
            AttributeValue.bHasData = true;
        }
        else
        {
            UE_LOG(LogArcwarePlugin, Warning, TEXT("No component Ids found while parsing attribute type: %s"), *TypeString);
        }
        break;
    }

    case EArcweaveAttributeValueDataType::String:
    case EArcweaveAttributeValueDataType::StringRichText:
    case EArcweaveAttributeValueDataType::Boolean:
    case EArcweaveAttributeValueDataType::Integer:
    case EArcweaveAttributeValueDataType::Float:
    {
        const TSharedPtr<FJsonValue>* DataValue = ValueObject->Values.Find(TEXT("data"));
        if (DataValue != nullptr)
        {
            AttributeValue.bHasData = TryNormalizeVariableValue(
                *DataValue,
                TypeString,
                true,
                AttributeValue.Data);
        }
        break;
    }

    case EArcweaveAttributeValueDataType::AssetList:
    {
        UE_LOG(LogArcwarePlugin, Warning, TEXT("Support for attribute type %s not implemented yet"), *TypeString);
        break;
    }

    default:
        break;
    }
}

TArray<FArcweaveBoardData> UArcweaveSubsystem::ParseBoard(const TSharedPtr<FJsonObject>& MainJsonObject)
{
    TArray<FArcweaveBoardData> Boards;
    const TSharedPtr<FJsonObject>* BoardsObject;
    if (MainJsonObject->TryGetObjectField(TEXT("boards"), BoardsObject))
    {
        for (const auto& BoardPair : BoardsObject->Get()->Values)
        {
            const TSharedPtr<FJsonObject> BoardValueObject = BoardPair.Value->AsObject();
            FArcweaveBoardData Board;
            Board.BoardId = BoardPair.Key;

            if (!BoardValueObject->TryGetStringField(TEXT("name"), Board.Name))
            {
                UE_LOG(LogArcwarePlugin, Error, TEXT("Board name not found for board %s"), *Board.BoardId);
            }
            if (BoardValueObject->TryGetStringField(TEXT("customId"), Board.CustomId))
            {
                UE_LOG(LogArcwarePlugin, Log, TEXT("Custom id for board %s is: %s"), *Board.BoardId, *Board.CustomId);
            }

            Board.Elements = ParseElements(MainJsonObject, BoardValueObject, Board);
            Board.Branches = ParseBranches(MainJsonObject, BoardValueObject, Board);
            Board.Jumpers = ParseJumpers(MainJsonObject, BoardValueObject, Board);
            Board.Connections = ParseConnections(FString("connections"), MainJsonObject, BoardValueObject, Board);
            Board.Attributes = ParseObjectAttributes(MainJsonObject, BoardValueObject);
            Boards.Add(Board);
        }
    }
    return Boards;
}

TMap<FString, FArcweaveVariable> UArcweaveSubsystem::ParseVariables(const TSharedPtr<FJsonObject>& MainJsonObject)
{
    TMap<FString, FArcweaveVariable> InitialVars;

    const TSharedPtr<FJsonObject>* VariablesObject;
    if (MainJsonObject->TryGetObjectField(TEXT("variables"), VariablesObject))
    {
        for (const auto& VariablePair : VariablesObject->Get()->Values)
        {
            const TSharedPtr<FJsonObject> VarObject = VariablePair.Value->AsObject();
            if (!VarObject.IsValid() || VarObject->HasField(TEXT("children")))
            {
                continue;
            }

            FArcweaveVariable Variable;
            Variable.Id = VariablePair.Key;
            VarObject->TryGetStringField(TEXT("name"), Variable.Name);
            VarObject->TryGetStringField(TEXT("type"), Variable.Type);

            const TSharedPtr<FJsonValue>* Value = VarObject->Values.Find(TEXT("value"));
            if (Value == nullptr || !TryNormalizeVariableValue(*Value, Variable.Type, false, Variable.Value))
            {
                UE_LOG(LogArcwarePlugin, Error, TEXT("Variable %s has a missing or invalid value"), *Variable.Id);
                continue;
            }

            Variable.DefaultValue = Variable.Value;
            Variable.bHasDefaultValue = true;

            if (VarObject->TryGetStringField(TEXT("cType"), Variable.cType))
            {
                if (Variable.cType == TEXT("boards"))
                {
                    FString BoardId;
                    if (!VarObject->TryGetStringField(TEXT("cId"), BoardId))
                    {
                        UE_LOG(LogArcweavePlugin, Error, TEXT("The value cId should be present in variable %s"), *Variable.Id);
                        continue;
                    }

                    for (const FArcweaveBoardData& Board : ProjectData.Boards)
                    {
                        if (Board.BoardId == BoardId)
                        {
                            Variable.Scope = Board.CustomId;
                            break;
                        }
                    }

                    if (Variable.Scope.IsEmpty())
                    {
                        UE_LOG(LogArcweavePlugin, Error, TEXT("Cannot find board %s for variable %s"), *BoardId, *Variable.Id);
                        continue;
                    }
                }
            }
            InitialVars.Add(Variable.Id, Variable);
        }
    }

    const auto AddAttributeVariables = [&InitialVars](
        const TArray<FArcweaveAttributeData>& Attributes,
        const FString& OwnerId,
        const FString& OwnerCustomId,
        const EArcweaveAttributeDataType OwnerType,
        const TCHAR* OwnerTypeName)
    {
        if (OwnerCustomId.IsEmpty())
        {
            return;
        }

        for (const FArcweaveAttributeData& Attribute : Attributes)
        {
            if (!IsVariableAttribute(Attribute)
                || Attribute.cType != OwnerType
                || Attribute.cId != OwnerId)
            {
                continue;
            }

            if (InitialVars.Contains(Attribute.Id))
            {
                UE_LOG(LogArcwarePlugin, Warning, TEXT("Ignoring duplicate runtime variable id %s"), *Attribute.Id);
                continue;
            }

            FArcweaveVariable Variable;
            Variable.Id = Attribute.Id;
            Variable.Name = Attribute.CustomId;
            Variable.Type = GetVariableTypeName(Attribute.Value.Type);
            Variable.Value = Attribute.Value.Data;
            Variable.DefaultValue = Attribute.Value.Data;
            Variable.bHasDefaultValue = true;
            Variable.cType = OwnerTypeName;
            Variable.Scope = OwnerCustomId;
            InitialVars.Add(Variable.Id, Variable);
        }
    };

    for (const FArcweaveBoardData& Board : ProjectData.Boards)
    {
        AddAttributeVariables(Board.Attributes, Board.BoardId, Board.CustomId, EArcweaveAttributeDataType::Boards, TEXT("boards"));
    }
    for (const TPair<FString, FArcweaveComponentData>& ComponentPair : ProjectData.ComponentsMap)
    {
        const FArcweaveComponentData& Component = ComponentPair.Value;
        AddAttributeVariables(Component.Attributes, Component.Id, Component.CustomId, EArcweaveAttributeDataType::Components, TEXT("components"));
    }

    return InitialVars;
}

TArray<FArcweaveConnectionsData> UArcweaveSubsystem::ParseConnections(const FString& FieldName,
    const TSharedPtr<FJsonObject>& MainJsonObject,
    const TSharedPtr<FJsonObject>& ParentValueObject,
    FArcweaveBoardData& BoardObjRef)
{
    // Parse "connections" as an array of connection data structs
    TArray<FArcweaveConnectionsData> Connections;
    TArray<FString> ConnectionsArrayStrings;

    FString DesiredLocale = FString("");
    bool bFallbackToDefaultLanguage = false;
    GetLanguageSettings(DesiredLocale, bFallbackToDefaultLanguage);

    if (ParentValueObject->TryGetStringArrayField(FieldName, ConnectionsArrayStrings))
    {
        for (const FString& ConnectionId : ConnectionsArrayStrings)
        {
            // Extract connections
            const TSharedPtr<FJsonObject>* ConnectionsObject;
            if (MainJsonObject->TryGetObjectField(TEXT("connections"), ConnectionsObject))
            {
                for (const auto& ConnectionPair : ConnectionsObject->Get()->Values)
                {
                    if (FString(ConnectionPair.Key) == ConnectionId)
                    {
                        FArcweaveConnectionsData Connection;
                        Connection.Id = ConnectionPair.Key;
                        const TSharedPtr<FJsonObject> ConObject = ConnectionPair.Value->AsObject();

                        if (ConObject.IsValid())
                        {
                            FString RawLabel = FString("");

                            if (HasLocalizedContents())
                            {
                                RawLabel = GetTranslatedContent(ConnectionId, TEXT("label"), DesiredLocale, bFallbackToDefaultLanguage);
                            }
                            else 
                            {
                                ConObject->TryGetStringField(TEXT("label"), RawLabel);
                            }

                            Connection.Label = ProcessConnectionLabel(RawLabel);

                            ConObject->TryGetStringField(TEXT("type"), Connection.Type);
                            ConObject->TryGetStringField(TEXT("theme"), Connection.Theme);
                            ConObject->TryGetStringField(TEXT("sourceid"), Connection.Sourceid);
                            ConObject->TryGetStringField(TEXT("targetid"), Connection.Targetid);
                            ConObject->TryGetStringField(TEXT("sourceType"), Connection.SourceType);
                            ConObject->TryGetStringField(TEXT("targetType"), Connection.TargetType);
                            //LogStructFields(&Connection, FArcweaveConnectionsData::StaticStruct());
                        }
                        Connections.Add(Connection);
                    }
                }
            }
        }
    }
    return Connections;
}

TArray<FArcweaveElementData> UArcweaveSubsystem::ParseElements(
    const TSharedPtr<FJsonObject>& MainJsonObject,
    const TSharedPtr<FJsonObject>& BoardValueObject,
    FArcweaveBoardData& BoardObjRef)
{
    TArray<FArcweaveElementData> Elements;
    // Parse "elements" as an array of element data structs
    TArray<FString> ElementArrayStrings;
    if (BoardValueObject->TryGetStringArrayField(TEXT("elements"), ElementArrayStrings))
    {
        //then search for the element pairs
        for (const FString& ElementId : ElementArrayStrings)
        {
            FArcweaveElementData Element = ExtractElementData(MainJsonObject, ElementId, BoardObjRef);
            Elements.Add(Element);
        }
    }
    return Elements;
}

TArray<FArcweaveBranchData> UArcweaveSubsystem::ParseBranches(const TSharedPtr<FJsonObject>& MainJsonObject, const TSharedPtr<FJsonObject>& BoardValueObject, FArcweaveBoardData& OutBoardObj)
{
    TArray<FArcweaveBranchData> Branches;
    TArray<FString> BranchesArrayStrings;
    if (BoardValueObject->TryGetStringArrayField(TEXT("branches"), BranchesArrayStrings))
    {
        //then search for the element pairs
        for (const FString& BranchId : BranchesArrayStrings)
        {
            // Extract branches
            const TSharedPtr<FJsonObject>* BranchObject;
            if (MainJsonObject->TryGetObjectField(TEXT("branches"), BranchObject))
            {
                // Iterate through the "branches" object
                for (const auto& BranchPair : BranchObject->Get()->Values)
                {
                    if (FString(BranchPair.Key) == BranchId)
                    {
                        FArcweaveBranchData Branch = FArcweaveBranchData();
                        Branch.Id = BranchPair.Key;
                        const TSharedPtr<FJsonObject>& BranchDataObject = BranchPair.Value->AsObject();

                        // Extract "conditions" object
                        const TSharedPtr<FJsonObject>& ConditionsObject = BranchDataObject->GetObjectField(TEXT("conditions"));

                        // Extract "ifCondition"
                        Branch.IfCondition = ParseConditionData(MainJsonObject, ConditionsObject, FString("ifCondition"), OutBoardObj);
                        Branch.ElseCondition = ParseConditionData(MainJsonObject, ConditionsObject, FString("elseCondition"), OutBoardObj);

                        // Extract "elseIfConditions" array
                        const TArray<TSharedPtr<FJsonValue>>* ElseIfConditionsArray = nullptr;
                        if (ConditionsObject->TryGetArrayField(TEXT("elseIfConditions"), ElseIfConditionsArray))
                        {
                            for (const auto& ElseIfValue : *ElseIfConditionsArray)
                            {
                                FString ElseIfId = ElseIfValue->AsString();
                                FArcweaveConditionData ElseIfData = ParseConditionById(MainJsonObject, ElseIfId);

                                Branch.ElseIfConditions.Add(MoveTemp(ElseIfData));
                            }
                        }

                        // Add the parsed branch data to the map
                        Branches.Add(Branch); // Add the branch to the array
                    }
                }
            }
        }
    }
    return Branches;
}

FArcweaveConditionData UArcweaveSubsystem::ParseConditionById(
    const TSharedPtr<FJsonObject>& MainJsonObject,
    const FString& ConditionId)
{
    FArcweaveConditionData ConditionData;
    ConditionData.Id = ConditionId;

    // Pull out the "conditions" block from the root
    const TSharedPtr<FJsonObject>* ConditionsRoot = nullptr;
    if (!MainJsonObject->TryGetObjectField(TEXT("conditions"), ConditionsRoot))
    {
        return ConditionData;
    }

    if (const TSharedPtr<FJsonValue> Found = ConditionsRoot->Get()->TryGetField(ConditionId))
    {
        const TSharedPtr<FJsonObject>& Obj = Found->AsObject();

        FString Output;
        if (Obj->TryGetStringField(TEXT("output"), Output))
            ConditionData.Output = Output;

        FString Script;
        if (Obj->TryGetStringField(TEXT("script"), Script))
            ConditionData.Script = Script;
    }

    return ConditionData;
}


TArray<FArcweaveJumpersData> UArcweaveSubsystem::ParseJumpers(const TSharedPtr<FJsonObject>& MainJsonObject,
    const TSharedPtr<FJsonObject>& BoardValueObject, FArcweaveBoardData& OutBoardObj)
{
    TArray<FArcweaveJumpersData> Jumpers;
    TArray<FString> JumpersArrayStrings;
    if (BoardValueObject->TryGetStringArrayField(TEXT("jumpers"), JumpersArrayStrings))
    {
        //then search for the elements for jumpers
        for (const FString& JumperId : JumpersArrayStrings)
        {
            // Extract jumpers
            const TSharedPtr<FJsonObject>* JumperObject;
            if (MainJsonObject->TryGetObjectField(TEXT("jumpers"), JumperObject))
            {
                // Iterate through the "jumpers" object
                for (const auto& JumperPair : JumperObject->Get()->Values)
                {
                    if (FString(JumperPair.Key) == JumperId)
                    {
                        FArcweaveJumpersData Jumper = FArcweaveJumpersData();
                        Jumper.Id = JumperPair.Key;
                        const TSharedPtr<FJsonObject>& JumperDataObject = JumperPair.Value->AsObject();

                        if (JumperDataObject.IsValid())
                        {
                            FString ElementId = FString("");
                            JumperDataObject->TryGetStringField(TEXT("elementId"), ElementId);
                            FArcweaveElementData Element = ExtractElementData(MainJsonObject, ElementId, OutBoardObj);
                            Jumper.ElementData = Element;
                        }
                        Jumpers.Add(Jumper);
                    }
                }
            }
        }
    }
    return Jumpers;
}

FArcweaveElementData UArcweaveSubsystem::ExtractElementData(
    const TSharedPtr<FJsonObject>& MainJsonObject,
    const FString& ElementId,
    FArcweaveBoardData& BoardObjRef)
{
    FArcweaveElementData Element;
    const TSharedPtr<FJsonObject>* ElementsObject;

    FString DesiredLocale = FString("");
    bool bFallbackToDefaultLanguage = false;
    GetLanguageSettings(DesiredLocale, bFallbackToDefaultLanguage);

    if (MainJsonObject->TryGetObjectField(TEXT("elements"), ElementsObject))
    {
        for (const auto& ElementPair : ElementsObject->Get()->Values)
        {
            if (FString(ElementPair.Key) == ElementId)
            {
                Element.Id = ElementPair.Key;
                const TSharedPtr<FJsonObject> ElementValueObject = ElementPair.Value->AsObject();

                if (ElementValueObject.IsValid())
                {
                    //inti visits object for the transpiler

                    //get the values from the json object
                    ElementValueObject->TryGetStringField(TEXT("theme"), Element.Theme);
                    
                    FString DirtyTitle = FString("");

                    if (HasLocalizedContents()) 
                    {
                        DirtyTitle = GetTranslatedContent(Element.Id, TEXT("title"), DesiredLocale, bFallbackToDefaultLanguage);
                        Element.Content = GetTranslatedContent(Element.Id, TEXT("content"), DesiredLocale, bFallbackToDefaultLanguage);
                    }
                    else
                    {
                        ElementValueObject->TryGetStringField(TEXT("title"), DirtyTitle);
                        ElementValueObject->TryGetStringField(TEXT("content"), Element.Content);
                    }

                    Element.Title = RemoveHtmlTags(ReplacePattern(DirtyTitle, BreakRegex, TEXT(" "))).TrimStartAndEnd();
                    //FArcscriptTranspilerOutput Output = RunTranspiler(DirtyContent, Element.Id, ProjectData.InitialVars, BoardObj.Visits);
                    Element.Outputs = ParseConnections(FString("outputs"), MainJsonObject, ElementValueObject, BoardObjRef);
                    Element.ComponentIds = ParseComponentIds(ElementValueObject);
                    Element.Attributes = ParseObjectAttributes(MainJsonObject, ElementValueObject);
                }
            }
        }
    }
    return Element;
}

FArcweaveConditionData UArcweaveSubsystem::ParseConditionData(const TSharedPtr<FJsonObject>& MainJsonObject, const TSharedPtr<FJsonObject>& ConditionsObject, const FString& ConditionName, FArcweaveBoardData& OutBoardObj)
{
    FArcweaveConditionData ConditionData = FArcweaveConditionData();
    FString IfConditionOutputId = FString("");
    if (ConditionsObject->TryGetStringField(ConditionName, IfConditionOutputId))
    {
        const TSharedPtr<FJsonObject>* ConditionsObjectField;
        if (MainJsonObject->TryGetObjectField(TEXT("conditions"), ConditionsObjectField))
        {
            // Iterate through the "branches" object
            for (const auto& ConditionPair : ConditionsObjectField->Get()->Values)
            {
                if (FString(ConditionPair.Key) == IfConditionOutputId)
                {
                    const TSharedPtr<FJsonObject>& ConditionDataObject = ConditionPair.Value->AsObject();
                    ConditionData.Id = ConditionPair.Key;
                    //output
                    FString Output = FString("");
                    if (ConditionDataObject->TryGetStringField(TEXT("output"), Output))
                    {
                        ConditionData.Output = Output;

                    }
                    //script
                    FString Script = FString("");
                    if (ConditionDataObject->TryGetStringField(TEXT("script"), Script))
                    {
                        // A blank script stays blank: "empty" could be a variable
                        ConditionData.Script = Script;
                    }
                }
            }
        }
    }
    return ConditionData;
}


TMap<FString, int> UArcweaveSubsystem::InitVisits(const TSharedPtr<FJsonObject>& MainJsonObject)
{
    //add the visits to the board data
    TMap<FString, int> AllVisits;
    const TSharedPtr<FJsonObject>* ElementsObject;
    if (MainJsonObject->TryGetObjectField(TEXT("elements"), ElementsObject))
    {
        for (const auto& ElementPair : ElementsObject->Get()->Values)
        {
            AllVisits.Add(FString(ElementPair.Key), 0);
        }
    }
    const TSharedPtr<FJsonObject>* ConnectionsObject;
    if (MainJsonObject->TryGetObjectField(TEXT("connections"), ConnectionsObject))
    {
        for (const auto& ConnectionPair : ConnectionsObject->Get()->Values)
        {
            AllVisits.Add(FString(ConnectionPair.Key), 0);
        }
    }
    const TSharedPtr<FJsonObject>* BranchesObject;
    if (MainJsonObject->TryGetObjectField(TEXT("branches"), BranchesObject))
    {
        for (const auto& BranchPair : BranchesObject->Get()->Values)
        {
            AllVisits.Add(FString(BranchPair.Key), 0);
        }
    }

    const TSharedPtr<FJsonObject>* ConditionsObject;
    if (MainJsonObject->TryGetObjectField(TEXT("conditions"), ConditionsObject))
    {
        for (const auto& ConditionPair : ConditionsObject->Get()->Values)
        {
            AllVisits.Add(FString(ConditionPair.Key), 0);
        }
    }

    const TSharedPtr<FJsonObject>* JumpersObject;
    if (MainJsonObject->TryGetObjectField(TEXT("jumpers"), JumpersObject))
    {
        for (const auto& JumperPair : JumpersObject->Get()->Values)
        {
            AllVisits.Add(FString(JumperPair.Key), 0);
        }
    }

    return AllVisits;
}

TArray<FString> UArcweaveSubsystem::ParseComponentIds(const TSharedPtr<FJsonObject>& ElementValueObject)
{
    // "components" is optional: an element without it simply has no components.
    TArray<FString> ComponentsStringArray;
    ElementValueObject->TryGetStringArrayField(TEXT("components"), ComponentsStringArray);
    return ComponentsStringArray;
}

TMap<FString, FArcweaveComponentData> UArcweaveSubsystem::ParseAllComponents(const TSharedPtr<FJsonObject>& MainJsonObject)
{
    // Parse "components" as a map of component data structs, keyed by component id
    TMap<FString, FArcweaveComponentData> ComponentsMap;

    const TSharedPtr<FJsonObject>* CompObject;
    if (MainJsonObject->TryGetObjectField(TEXT("components"), CompObject))
    {
        // Get settings 
        FString DesiredLocale = FString("");
        bool bFallbackToDefaultLanguage = false;
        GetLanguageSettings(DesiredLocale, bFallbackToDefaultLanguage);

        for (const auto& CompPair : CompObject->Get()->Values)
        {
            FArcweaveComponentData AWComponent;
            AWComponent.Id = CompPair.Key;
            const TSharedPtr<FJsonObject> ComponentValueObject = CompPair.Value->AsObject();

            if (ComponentValueObject.IsValid())
            {
                // With multiple locales the name is stored in "contents", not on the component
                if (HasLocalizedContents())
                {
                    AWComponent.Name = GetTranslatedContent(AWComponent.Id, TEXT("name"), DesiredLocale, bFallbackToDefaultLanguage);
                }
                else
                {
                    ComponentValueObject->TryGetStringField(TEXT("name"), AWComponent.Name);
                }
                // Extract the "customId" and "root"
                ComponentValueObject->TryGetStringField(TEXT("customId"), AWComponent.CustomId);
                ComponentValueObject->TryGetBoolField(TEXT("root"), AWComponent.Root);
                ComponentValueObject->TryGetStringArrayField(TEXT("children"), AWComponent.Children);
                AWComponent.Assets = ParseComponentAsset(ComponentValueObject);
                AWComponent.Attributes = ParseObjectAttributes(MainJsonObject, ComponentValueObject);

                ComponentsMap.Add(AWComponent.Id, AWComponent);
            }
        }
    }
    return ComponentsMap;
}

TArray<FArcweaveConditionData> UArcweaveSubsystem::ParseAllConditions(const TSharedPtr<FJsonObject>& MainJsonObject)
{
    TArray<FArcweaveConditionData> Conditions;
    const TSharedPtr<FJsonObject>* CondObject;
    if (MainJsonObject->TryGetObjectField(TEXT("conditions"), CondObject))
    {
        for (const auto& CompPair : CondObject->Get()->Values)
        {
            FArcweaveConditionData ConditionData;
            ConditionData.Id = CompPair.Key;
            const TSharedPtr<FJsonObject> ComponentValueObject = CompPair.Value->AsObject();

            if (ComponentValueObject.IsValid())
            {
                ComponentValueObject->TryGetStringField(TEXT("output"), ConditionData.Output);
                ComponentValueObject->TryGetStringField(TEXT("script"), ConditionData.Script);
                Conditions.Add(ConditionData);
            }
        }
    }
    return Conditions;
}

TArray<FArcweaveConnectionsData> UArcweaveSubsystem::ParseAllConnections(const TSharedPtr<FJsonObject>& MainJsonObject)
{
    FString DesiredLocale = FString("");
    bool bFallbackToDefaultLanguage = false;
    GetLanguageSettings(DesiredLocale, bFallbackToDefaultLanguage);

    TArray<FArcweaveConnectionsData> Connections;
    const TSharedPtr<FJsonObject>* CondObject;
    if (MainJsonObject->TryGetObjectField(TEXT("connections"), CondObject))
    {
        
        for (const auto& CompPair : CondObject->Get()->Values)
        {
            FArcweaveConnectionsData ConditionData;
            ConditionData.Id = CompPair.Key;
            const TSharedPtr<FJsonObject> ComponentValueObject = CompPair.Value->AsObject();

            if (ComponentValueObject.IsValid())
            {
                
                if (HasLocalizedContents())
                {
                    ConditionData.Label = GetTranslatedContent(ConditionData.Id, TEXT("label"), DesiredLocale, bFallbackToDefaultLanguage);
                }
                else 
                {
                    ComponentValueObject->TryGetStringField(TEXT("label"), ConditionData.Label);
                }

                ComponentValueObject->TryGetStringField(TEXT("type"), ConditionData.Type);
                ComponentValueObject->TryGetStringField(TEXT("theme"), ConditionData.Theme);
                ComponentValueObject->TryGetStringField(TEXT("sourceid"), ConditionData.Sourceid);
                ComponentValueObject->TryGetStringField(TEXT("targetid"), ConditionData.Targetid);
                ComponentValueObject->TryGetStringField(TEXT("sourceType"), ConditionData.SourceType);
                ComponentValueObject->TryGetStringField(TEXT("targetType"), ConditionData.TargetType);
                Connections.Add(ConditionData);
            }
        }
    }
    return Connections;
}

FArcweaveCoverData UArcweaveSubsystem::ParseCoverData(const TSharedPtr<FJsonObject>& CoverValueObject)
{
    FArcweaveCoverData CoverData;
    if (CoverValueObject->HasField(TEXT("cover")))
    {
        TSharedPtr<FJsonObject> CoverObject = CoverValueObject->GetObjectField(TEXT("cover"));

        // Extract cover data
        CoverObject->TryGetStringField(TEXT("id"), CoverData.Id);
        CoverObject->TryGetStringField(TEXT("file"), CoverData.File);
        CoverObject->TryGetStringField(TEXT("type"), CoverData.Type);
    }
    return CoverData;
}

TArray<FArcweaveLocaleData> UArcweaveSubsystem::ParseProjectLocales(const TSharedPtr<FJsonObject>& MainJsonObject)
{
    TArray<FArcweaveLocaleData> Locales;
    const TArray<TSharedPtr<FJsonValue>>* LocalesArray;

    if (MainJsonObject->TryGetArrayField(TEXT("locales"), LocalesArray))
    {
        for (const TSharedPtr<FJsonValue>& LocaleValue : *LocalesArray)
        {
            const TSharedPtr<FJsonObject>* LocaleObject;
            if (LocaleValue->TryGetObject(LocaleObject))
            {
                FArcweaveLocaleData LocaleData;
                (*LocaleObject)->TryGetStringField(TEXT("iso"), LocaleData.Iso);
                (*LocaleObject)->TryGetStringField(TEXT("name"), LocaleData.Name);
                // "base" can be null, so check if it exists and is a string
                if ((*LocaleObject)->HasField(TEXT("base")))
                {
                    (*LocaleObject)->TryGetStringField(TEXT("base"), LocaleData.Base);
                }
                else
                {
                    LocaleData.Base = FString("");
                }
                Locales.Add(LocaleData);
            }
        }
    }
    return Locales;
}

#pragma region Locale Management
FString UArcweaveSubsystem::GetTranslatedContent(const FString& ContentKey, const FString& FieldName, const FString& CurrentLocale, bool ShouldFallback) const
{
    // Missing labels and names are expected (see IsOptionalContentField), so they are not reported
    const bool bReportMissing = !IsOptionalContentField(FieldName);

    FString OutTranslation;
    const FArcweaveContent* ContentPtr = ProjectData.Contents.GetContent(ContentKey);
    if (ContentPtr == nullptr)
    {
        if (bReportMissing)
        {
            UE_LOG(LogArcwarePlugin, Warning, TEXT("ContentKey '%s' not found in Contents."), *ContentKey);
        }
        return FString();
    }

    const FArcweaveContent& Content = *ContentPtr;

    // Try direct translation first
    if (TryGetUsableTranslation(OutTranslation, Content, CurrentLocale, FieldName))
    {
        return OutTranslation;
    }

    if (ShouldFallback && TryToFindFallbackTranslation(OutTranslation, Content, FieldName, CurrentLocale))
    {
        return OutTranslation;
    }

    if (bReportMissing)
    {
        UE_LOG(LogArcwarePlugin, Warning, TEXT("No translation found for ContentKey '%s', FieldName '%s', Locale '%s'."), *ContentKey, *FieldName, *CurrentLocale);
    }
    return FString();
}

bool UArcweaveSubsystem::TryToFindFallbackTranslation(FString& OutTranslation, const FArcweaveContent& Content, const FString& FieldName, const FString& CurrentLocale) const
{
    TSet<FString> VisitedLocales;

    FString NextLocale = CurrentLocale;
    do
    {
        VisitedLocales.Add(NextLocale);
        FString FallbackLocale = GetFallbackLanguageForLocale(NextLocale);
        if (FallbackLocale.IsEmpty())
        {
            // End of the chain: the default locale has no base
            break;
        }

        if (VisitedLocales.Contains(FallbackLocale))
        {
            UE_LOG(
                LogArcwarePlugin,
                Warning,
                TEXT("Loop of fallback locales identified while trying to find fallback locale for '%s' while visiting locale '%s' (e.g. fr->it, it->dt, dt->it)."),
                *CurrentLocale,
                *NextLocale
            );
            break;
        }

        if (TryGetUsableTranslation(OutTranslation, Content, FallbackLocale, FieldName))
        {
            return true;
        }
        NextLocale = FallbackLocale;
    }while(true);

    // The chain of base locales ends here: no translation is taken from unrelated locales
    return false;
}

void UArcweaveSubsystem::GetLanguageSettings(FString& OutDesiredLocale, bool& OutFallbackToDefaultLanguage)
{
    const UArcweaveSettings* ArcweaveSettings = GetDefault<UArcweaveSettings>();

    OutDesiredLocale = TEXT("");
    OutFallbackToDefaultLanguage = false;
    if (IsValid(ArcweaveSettings))
    {
        // Without "Use Locale" the project is shown in its default language
        OutDesiredLocale = ArcweaveSettings->GetUseLocale() ? ArcweaveSettings->GetLocale() : FString();
        OutFallbackToDefaultLanguage = ArcweaveSettings->GetFallbackToDefaultLocale();
    }

    if (HasLocalizedContents())
    {
        // The translations are indexed by project locale: use the matching one
        // or the default project locale if it is not available (reported once in ReportUnavailableConfiguredLocale)
        FString ProjectLocale;
        OutDesiredLocale = TryResolveProjectLocale(ProjectLocale, OutDesiredLocale) ? ProjectLocale : GetDefaultProjectLocale();
    }
}

void UArcweaveSubsystem::ApplyLocaleToElement(FArcweaveElementData& Element, const FString& Locale, bool bFallbackToDefaultLanguage)
{
    // A jumper without a valid target has an empty element
    if (Element.Id.IsEmpty())
    {
        return;
    }

    Element.Title = RemoveHtmlTags(ReplacePattern(GetTranslatedContent(Element.Id, TEXT("title"), Locale, bFallbackToDefaultLanguage),
        BreakRegex, TEXT(" "))).TrimStartAndEnd();
    Element.Content = GetTranslatedContent(Element.Id, TEXT("content"), Locale, bFallbackToDefaultLanguage);

    // Outputs are copies of the board connections, so they need to be updated separately
    for (FArcweaveConnectionsData& Output : Element.Outputs)
    {
        Output.Label = ProcessConnectionLabel(GetTranslatedContent(Output.Id, TEXT("label"), Locale, bFallbackToDefaultLanguage));
    }
}

bool UArcweaveSubsystem::UpdateContentsWithLocale(const FString& DesiredLocale)
{
    if (!HasLocales())
    {
        UE_LOG(LogArcwarePlugin, Warning, TEXT("The project has a single locale or no translated contents - can't change the language to '%s'. Nothing was changed."), *DesiredLocale);
        return false;
    }

    // Validate the locale before touching anything: an unknown one would blank (or mix up) all the texts
    FString Locale;
    if (!TryResolveProjectLocale(Locale, DesiredLocale))
    {
        UE_LOG(LogArcwarePlugin, Warning, TEXT("Can't change the language to '%s': it is not one of the project locales (%s). Nothing was changed."),
            *DesiredLocale, *GetProjectLocalesAsString());
        return false;
    }

    const UArcweaveSettings* ArcweaveSettings = GetDefault<UArcweaveSettings>();
    if (!IsValid(ArcweaveSettings))
    {
        UE_LOG(LogArcwarePlugin, Error, TEXT("Unable to change the language to %s - settings not available"), *Locale);
        return false;
    }

    const bool bFallbackToDefaultLanguage = ArcweaveSettings->GetFallbackToDefaultLocale();

    for (auto& board : ProjectData.Boards)
    {
        // Elements only reference components by id (ComponentIds): names are updated in ComponentsMap below
        for (FArcweaveElementData& element : board.Elements)
        {
            ApplyLocaleToElement(element, Locale, bFallbackToDefaultLanguage);
        }

        // Each jumper keeps its own copy of the element it points to
        for (FArcweaveJumpersData& jumper : board.Jumpers)
        {
            ApplyLocaleToElement(jumper.ElementData, Locale, bFallbackToDefaultLanguage);
        }

        for (FArcweaveConnectionsData& connection : board.Connections)
        {
            connection.Label = ProcessConnectionLabel(GetTranslatedContent(connection.Id, TEXT("label"), Locale, bFallbackToDefaultLanguage));
        }
    }

    // All the project components, not only the ones referenced by elements
    for (TPair<FString, FArcweaveComponentData>& ComponentPair : ProjectData.ComponentsMap)
    {
        ComponentPair.Value.Name = GetTranslatedContent(ComponentPair.Key, TEXT("name"), Locale, bFallbackToDefaultLanguage);
    }

    // Keep the flat connections list in sync
    for (FArcweaveConnectionsData& connection : ProjectData.Connections)
    {
        connection.Label = GetTranslatedContent(connection.Id, TEXT("label"), Locale, bFallbackToDefaultLanguage);
    }

    if (OnArcweaveLanguageChanged.IsBound())
    {
        OnArcweaveLanguageChanged.Broadcast(Locale);
    }

    return true;
}
#pragma endregion

bool UArcweaveSubsystem::ParseResponse(const FString& ResponseString)
{
    TSharedPtr<FJsonObject> RootObject;
    // Convert the response to a JSON object
    TSharedPtr<FJsonObject> JsonObject;
    TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(ResponseString);

    if (!FJsonSerializer::Deserialize(Reader, JsonObject) || !JsonObject.IsValid())
    {
        // Failed to parse the response
        UE_LOG(LogArcwarePlugin, Error, TEXT("Failed to parse the HTTP Response!"));
        return false;
    }

    RootObject = JsonObject;
    const TSharedPtr<FJsonObject>* OutObject;
    // this should be true when retriving from the web API
    if (JsonObject->TryGetObjectField(TEXT("project"), OutObject))
    {
        RootObject = *OutObject;
    }

    // Extract project name and cover data     
    FString ProjectName;
    if (RootObject->TryGetStringField(TEXT("name"), ProjectName) && !ProjectName.IsEmpty())
    {
        // Validate the export before touching the current project. A malformed response
        // must not partially replace a working session.
        for (const TCHAR* Field : {TEXT("boards"), TEXT("elements"), TEXT("components"), TEXT("variables")})
        {
            const TSharedPtr<FJsonObject>* Object = nullptr;
            if (!RootObject->TryGetObjectField(Field, Object)) return false;
        }
        ProjectData.Name = ProjectName;
        // Validated against the imported boards below, once they are parsed
        FString StartingElementId;
        RootObject->TryGetStringField(TEXT("startingElement"), StartingElementId);
        // Locales and contents are used by the parsers below, so they need to be first
        ProjectData.Locales = ParseProjectLocales(RootObject);
        ProjectData.Contents = ParseAllContents(RootObject);
        ProjectData.Cover = ParseCoverData(RootObject);

        ReportUnavailableConfiguredLocale();
        ProjectData.ComponentsMap = ParseAllComponents(RootObject);
        ProjectData.Conditions = ParseAllConditions(RootObject);
        ProjectData.Connections = ParseAllConnections(RootObject);
        ProjectData.Boards = ParseBoard(RootObject);
        ProjectData.StartingElementId = ValidateStartingElement(RootObject, StartingElementId);
        ProjectData.CurrentVars = ParseVariables(RootObject);
        ProjectData.Visits = InitVisits(RootObject);
        ProjectFingerprint = GetProjectFingerprint(RootObject);
        OnArcweaveResponseReceived.Broadcast(ProjectData);
        return true;
    }
    else
    {
        UE_LOG(LogArcwarePlugin, Error, TEXT("Project name is invalid!"));
    }
    return false;
}

FString UArcweaveSubsystem::ValidateStartingElement(const TSharedPtr<FJsonObject>& MainJsonObject, const FString& StartingElementId) const
{
    // A project can have no starting element, or one that was deleted or left out of the export:
    // the import still succeeds, like in the Unity plugin, but the story can't be started from it
    if (StartingElementId.IsEmpty())
    {
        UE_LOG(LogArcwarePlugin, Warning, TEXT("Arcweave import: the project has no starting element. Set one in Arcweave to play it."));
        return FString();
    }

    const TSharedPtr<FJsonObject>* ElementsObject = nullptr;
    if (!MainJsonObject->TryGetObjectField(TEXT("elements"), ElementsObject) || !(*ElementsObject)->HasTypedField<EJson::Object>(StartingElementId))
    {
        UE_LOG(LogArcwarePlugin, Warning, TEXT("Arcweave import: the project's starting element '%s' was not found in the project. Set one in Arcweave to play it."), *StartingElementId);
        return FString();
    }

    // Only the elements of the imported boards can be run, e.g. an export of some boards can leave out the starting element's board
    for (const FArcweaveBoardData& Board : ProjectData.Boards)
    {
        for (const FArcweaveElementData& Element : Board.Elements)
        {
            if (Element.Id == StartingElementId)
            {
                return StartingElementId;
            }
        }
    }

    UE_LOG(LogArcwarePlugin, Warning, TEXT("Arcweave import: the project's starting element '%s' is not on any imported board. Set one in Arcweave to play it."), *StartingElementId);
    return FString();
}

FArcweaveContents UArcweaveSubsystem::ParseAllContents(const TSharedPtr<FJsonObject>& MainJsonObject)
{
    FArcweaveContents ParsedContents;

    const TSharedPtr<FJsonObject>* ContentsObject;
    if (MainJsonObject->TryGetObjectField(TEXT("contents"), ContentsObject))
    {
        // Iterate through all entries in the "contents" object
        for (const auto& ContentPair : ContentsObject->Get()->Values)
        {
            const FString ContentId(ContentPair.Key);
            const TSharedPtr<FJsonObject> ContentData = TryGetJsonObject(ContentPair.Value);

            if (!ContentData.IsValid())
            {
                UE_LOG(LogArcwarePlugin, Warning, TEXT("UArcweaveSubsystem::ParseAllContents: Invalid ContentData for ContentId '%s'. Skipping this entry."), *ContentId);
                continue;
            }

            FArcweaveContent ArcweaveContent;

            // Parse localized string fields (e.g., label, title, content)
            for (const auto& FieldPair : ContentData->Values)
            {
                const FString FieldKey(FieldPair.Key);

                /* For the moment we will ignore status*/
                if (FieldKey.Compare(TEXT("_status")) == 0)
                {
                    continue;
                }
                const TSharedPtr<FJsonObject> LocalizedObject = TryGetJsonObject(FieldPair.Value);

                if (LocalizedObject.IsValid())
                {
                    // Parse translations for each locale
                    for (const auto& LocalePair : LocalizedObject->Values)
                    {
                        const FString Locale(LocalePair.Key);
                        const TSharedPtr<FJsonObject> LocaleData = TryGetJsonObject(LocalePair.Value);

                        if (LocaleData.IsValid())
                        {
                            FString Translation;
                            if (LocaleData->TryGetStringField(TEXT("text"), Translation))
                            {
                                ArcweaveContent.AddTranslationForKey(Locale, Translation, FieldKey);
                            }
                        }
                    }

                }
            }

            // Add the parsed content to the contents map
            ParsedContents.AddContent(ContentId, ArcweaveContent);
        }
    }

    return ParsedContents;
}

void UArcweaveSubsystem::OnEventCallback(const char* EventName)
{
    FString EventNameFString = FString(EventName);

    if (EventNameFString == "resetVisits")
    {
        // Reset visits in ProjectData
        ResetVisits();
    }

    // Broadcast the event to any listeners
    OnArcscriptEventReceived.Broadcast(EventNameFString);
}

void UArcweaveSubsystem::ResetVisits()
{
    for (auto& VisitPair : ProjectData.Visits)
    {
        VisitPair.Value = 0;
    }
}

FArcscriptTranspilerOutput UArcweaveSubsystem::RunTranspiler(const FString& NodeCode, const FString& OriginElementId,
    const TMap<FString, FArcweaveVariable>& InitialVars, const TMap<FString, int>& Visits, bool bShouldUpdateVariables /* = true*/)
{
    TGuardValue<bool> RunningScript(bIsRunningScript, true);

    // Create output
    FArcscriptTranspilerOutput Output;

    FarcweaveModule* arcweaveModule = FModuleManager::GetModulePtr<FarcweaveModule>("Arcweave");
    UArcscriptTranspilerWrapper* ArcscriptWrapper = arcweaveModule ? arcweaveModule->getArcscriptWrapper() : nullptr;

    // allocate arcscript wrapper

    if (ArcscriptWrapper)
    {
        UE_LOG(LogArcwarePlugin, Display, TEXT("Code=%s"), *NodeCode);
        UE_LOG(LogArcwarePlugin, Display, TEXT("ElementId=%s"), *OriginElementId);
        // A run that doesn't update variables must not change state through events either, e.g. resetVisits()
        std::function<void(const char*)> OnEvent = [](const char*) {};
        if (bShouldUpdateVariables)
        {
            OnEvent = std::bind(&UArcweaveSubsystem::OnEventCallback, this, std::placeholders::_1);
        }
        Output = ArcscriptWrapper->RunScript(NodeCode, OriginElementId, InitialVars, Visits, OnEvent);

        LogTranspilerOutput(Output);

        if (bShouldUpdateVariables)
        {
            UpdateVariables(Output);
        }

    }
    else
    {
        UE_LOG(LogArcwarePlugin, Error, TEXT("ArcscriptWrapper not initialized"));
        Output.bScriptFailed = true;
    }

    return Output;
}

void UArcweaveSubsystem::UpdateVariables(const FArcscriptTranspilerOutput& Output)
{
    TArray<FArcweaveVariable> ChangedVariables;
    for (const FArcscriptVariableChange& Change : Output.Changes)
    {
        if (!Change.Value.IsValid())
        {
            continue;
        }

        FArcweaveVariable* Variable = ProjectData.CurrentVars.Find(Change.Id);
        if (Variable == nullptr)
        {
            UE_LOG(LogArcwarePlugin, Warning, TEXT("Cannot apply change for unknown variable %s"), *Change.Id);
            continue;
        }

        UE_LOG(LogArcwarePlugin, Display, TEXT("Id='%s'"), *Change.Id);
        UE_LOG(LogArcwarePlugin, Display, TEXT("Type='%s'"), *Change.Type);

        if (Variable->Type == TEXT("string"))
        {
            Variable->Value = Change.Value->AsString();
        }
        else if (Variable->Type == TEXT("integer"))
        {
            int32 OutInt = 0;
            Change.Value->TryGetNumber(OutInt);
            Variable->Value = FString::FromInt(OutInt);
        }
        else if (Variable->Type == TEXT("boolean"))
        {
            Variable->Value = Change.Value->AsBool() ? TEXT("true") : TEXT("false");
        }
        else if (Variable->Type == TEXT("float"))
        {
            double OutFloat = 0.0;
            Change.Value->TryGetNumber(OutFloat);
            Variable->Value = FString::SanitizeFloat(OutFloat);
        }

        ChangedVariables.Add(*Variable);
        UE_LOG(LogArcwarePlugin, Display, TEXT("Update variable id %s, value %s"), *Variable->Id, *Variable->Value);
    }

    // Broadcast changes
    if (!ChangedVariables.IsEmpty())
    {
        OnArcweaveVariableChanged.Broadcast(ChangedVariables);
    }
}

void UArcweaveSubsystem::UpdateVariablesFromConnection(const FArcweaveConnectionsData& Connection)
{

    //find the connection in the project data
    for (const FArcweaveBoardData& Board : ProjectData.Boards)
    {
        for (const FArcweaveConnectionsData& Con : Board.Connections)
        {
            if (Con.Id == Connection.Id)
            {
                // Only labels with code can change variables
                if (ContainsCodePattern(Con.Label))
                {
                    // Same origin as when the label is rendered, so visits() refers to the source element
                    RunTranspiler(Con.Label, Con.Sourceid, ProjectData.CurrentVars, ProjectData.Visits, true);
                }
                return;
            }
        }
    }

    UE_LOG(LogArcwarePlugin, Warning, TEXT("Connection with id %s not found in project data"), *Connection.Id);

}


void UArcweaveSubsystem::LogTranspilerOutput(const FArcscriptTranspilerOutput& TranspilerOutput)
{
    UE_LOG(LogArcwarePlugin, Display, TEXT("--- TranspilerOutput ------"));

    // Log individual fields of FArcscriptTranspilerOutput
    UE_LOG(LogArcwarePlugin, Display, TEXT("Output='%s'"), *TranspilerOutput.Output);
    FString TypeToString = UEnum::GetValueAsString(TranspilerOutput.Type);
    UE_LOG(LogArcwarePlugin, Display, TEXT("Type=%s"), *TypeToString);
    UE_LOG(LogArcwarePlugin, Display, TEXT("ConditionResult=%s"), TranspilerOutput.ConditionResult ? TEXT("true") : TEXT("false"));

    // Log FArcscriptVariableChange objects in the Changes array
    for (const FArcscriptVariableChange& Change : TranspilerOutput.Changes)
    {
        UE_LOG(LogArcwarePlugin, Display, TEXT("Change:"));
        UE_LOG(LogArcwarePlugin, Display, TEXT("Id='%s'"), *Change.Id);
        UE_LOG(LogArcwarePlugin, Display, TEXT("Type='%s'"), *Change.Type);

        // Check if Value is valid before logging it
        if (Change.Value.IsValid())
        {
            //log value type based on a type variable
            if (Change.Type == FString("string"))
            {
                UE_LOG(LogArcwarePlugin, Display, TEXT("Value=%s"), *Change.Value->AsString());
            }
            else if (Change.Type == FString("integer"))
            {
                int outInt = 0;
                Change.Value->TryGetNumber(outInt);
                UE_LOG(LogArcwarePlugin, Display, TEXT("Value=%d"), outInt);
            }
            else if (Change.Type == FString("bool"))
            {
                FString result = Change.Value->AsBool() ? TEXT("true") : TEXT("false");
                UE_LOG(LogArcwarePlugin, Display, TEXT("Value=%s"), *result);
            }
            //we store float as double
            // because in UVariableChange there id no float possibility
            // we will consider every float from the Arweave plaform as double from now on
            // but we will write it as float in the platform
            else if (Change.Type == FString("float"))
            {
                double outDouble = 0;
                Change.Value->TryGetNumber(outDouble);
                UE_LOG(LogArcwarePlugin, Display, TEXT("Value=%f"), outDouble);
            }
        }
        else
        {
            UE_LOG(LogArcwarePlugin, Display, TEXT("Value is null"));
        }
    }
    UE_LOG(LogArcwarePlugin, Display, TEXT("--- TranspilerOutput END ------"));
}

void UArcweaveSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
    Super::Initialize(Collection);

    // we must read from engine config here
    //ArcweaveAPISettings = LoadArcweaveSettings();
}

void UArcweaveSubsystem::LogFetchStatus(const bool& Success, const FString& Message)
{
    //is suceces color green, if not red
    FColor Color = Success ? FColor::Green : FColor::Red;
    if (Success)
    {
        UE_LOG(LogArcwarePlugin, Log, TEXT("%s"), *Message);
    }
    else
    {
        UE_LOG(LogArcwarePlugin, Error, TEXT("%s"), *Message);
    }
    if (GEngine)
    {
        GEngine->AddOnScreenDebugMessage(-1, 5.f, Color, Message);
    }
}

void UArcweaveSubsystem::HandleFetch(FHttpRequestPtr Request, FHttpResponsePtr Response, bool bWasSuccessful)
{
    // A cancelled or superseded request must never replace a newer import.
    if (Request != ActiveFetchRequest) return;
    ActiveFetchRequest.Reset();
    if (!bWasSuccessful || !Response.IsValid())
    {
        CompleteImport(false, TEXT("Arcweave could not be reached or the request timed out. Check your connection and try again."));
        return;
    }

    int32 StatusCode = Response->GetResponseCode();
    FString ResponseBody = Response->GetContentAsString();

    if (StatusCode == 200)
    {
        const bool bParsed = ParseResponse(ResponseBody);
        CompleteImport(bParsed, bParsed ? TEXT("Arcweave project imported.") : TEXT("Arcweave returned an invalid project. The previous project was kept."));
    }
    else
    {
        const FString Message = (StatusCode == 401 || StatusCode == 403)
            ? TEXT("Arcweave rejected these credentials. Check the API token and project access.")
            : StatusCode == 404 ? TEXT("Arcweave project not found. Check the project hash.")
            : FString::Printf(TEXT("Arcweave import failed (HTTP %d). Please try again."), StatusCode);
        CompleteImport(false, Message);
    }
}

bool UArcweaveSubsystem::CompleteImport(bool bSuccess, const FString& Message)
{
    LogFetchStatus(bSuccess, Message);
    OnArcweaveFetchCompleted.Broadcast(bSuccess, Message);
    return bSuccess;
}
