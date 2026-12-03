#pragma once

#include "ArcweaveSubsystem.h"

#include "ArcweaveLocalImportTestTypes.generated.h"

UCLASS()
class UArcweaveLocalImportTestListener : public UObject
{
    GENERATED_BODY()

public:
    int32 CompletedEvents = 0;
    int32 ImportEvents = 0;
    bool bLastSuccess = false;
    FString LastMessage;

    void Reset()
    {
        CompletedEvents = 0;
        ImportEvents = 0;
        bLastSuccess = false;
        LastMessage.Reset();
    }

    UFUNCTION()
    void HandleFetchCompleted(bool bSuccess, const FString& Message)
    {
        ++CompletedEvents;
        bLastSuccess = bSuccess;
        LastMessage = Message;
    }

    UFUNCTION()
    void HandleProjectImported(const FArcweaveProjectData& Project)
    {
        ++ImportEvents;
    }
};
