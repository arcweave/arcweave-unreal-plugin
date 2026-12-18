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
    // ImportEvents when the last completion arrived, to check the order of the two events
    int32 ImportEventsAtCompletion = 0;
    bool bLastSuccess = false;
    FString LastMessage;

    void Reset()
    {
        CompletedEvents = 0;
        ImportEvents = 0;
        ImportEventsAtCompletion = 0;
        bLastSuccess = false;
        LastMessage.Reset();
    }

    UFUNCTION()
    void HandleFetchCompleted(bool bSuccess, const FString& Message)
    {
        ++CompletedEvents;
        ImportEventsAtCompletion = ImportEvents;
        bLastSuccess = bSuccess;
        LastMessage = Message;
    }

    UFUNCTION()
    void HandleProjectImported(const FArcweaveProjectData& Project)
    {
        ++ImportEvents;
    }
};
