#ifndef CANSDOQUEUE_H
#define CANSDOQUEUE_H

#include <Arduino.h>
#include <functional>
#include <queue>
#include "driver/twai.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

// Don't include CanSDO.h to avoid circular dependency
// Constants are defined in CanSDO.h and available when this is used

// SDO Request structure
struct CanSDORequest {
    enum Type { READ, WRITE };
    enum State { PENDING, IN_PROGRESS, COMPLETED, FAILED, TIMEOUT };

    Type type = READ;
    volatile State state = PENDING;
    uint16_t index = 0;        // SDO index
    uint8_t subIndex = 0;      // SDO subindex
    uint32_t writeValue = 0;   // Value to write (for WRITE requests)

    // Response data
    int32_t readValue = 0;     // Value read (for READ requests)
    int writeResult = 3;       // Result of write operation (CanSDO::SetResult), CommError until answered

    // Callbacks. Read callback gets ok=false on abort/timeout so callers never mistake a failure for 0.
    std::function<void(bool, int32_t)> readCallback;
    std::function<void(int)> writeCallback;

    // Set when a blocking caller gave up waiting. The queue still owns the request and
    // deletes it, but never calls back into the (gone) caller.
    volatile bool abandoned = false;
    // Blocking requests are deleted by the waiting caller, not the queue (avoids use-after-free).
    bool callerOwned = false;

    // Timing
    unsigned long requestTime = 0;
    unsigned long responseTime = 0;
    uint8_t retryCount = 0;

    // Request ID for debugging
    uint32_t requestId = 0;
};

class CanSDOQueue {
public:
    CanSDOQueue();
    void Setup();
    void Loop();  // Process queue, handle responses

    // Non-blocking request methods with callbacks. Return false if the queue is full.
    bool ReadValue(int paramId, std::function<void(bool, int32_t)> callback);
    bool WriteValue(int paramId, double value, std::function<void(int)> callback);

    // Blocking methods. Safe to call from the web server task (queue is mutex protected).
    // timeoutMs = 0 means "worst case for one request plus whatever is queued ahead of it".
    bool ReadValueBlocking(int paramId, int32_t &rawValue, uint16_t timeoutMs = 0);
    int WriteValueBlocking(int paramId, double value, uint16_t timeoutMs = 0);

    // Queue management
    size_t GetQueueDepth();
    bool IsBusy();
    void ClearQueue();

    // Statistics
    uint32_t GetCompletedRequests();
    uint32_t GetFailedRequests();
    uint32_t GetTimeoutRequests();

    // Worst case time for a single request: first try + retries, each with a delay before it.
    static const uint8_t MAX_RETRIES = 3;
    static const uint16_t REQUEST_TIMEOUT_MS = 100;
    static const uint16_t RETRY_DELAY_MS = 50;
    static const uint16_t WORST_CASE_MS = (MAX_RETRIES + 1) * REQUEST_TIMEOUT_MS + MAX_RETRIES * RETRY_DELAY_MS;
    static const size_t MAX_QUEUE_DEPTH = 16;

    // SDO values are fixed point with 5 fractional bits. Rounds, and handles negatives
    // (casting a negative double straight to uint32_t is undefined behaviour).
    static uint32_t ToFixedPoint(double value);

private:
    // State
    enum QueueState { IDLE, WAITING_FOR_RESPONSE, RETRY_DELAY };
    QueueState state;
    unsigned long stateStartTime;
    uint32_t nextRequestId;

    // Queue
    std::queue<CanSDORequest*> pendingRequests;
    CanSDORequest* currentRequest;
    SemaphoreHandle_t mutex;

    // Statistics
    uint32_t completedRequests;
    uint32_t failedRequests;
    uint32_t timeoutRequests;

    // Helper methods
    void lock();
    void unlock();
    bool enqueue(CanSDORequest* request);
    CanSDORequest* makeRequest(CanSDORequest::Type type, int paramId);
    void processQueue();
    void sendRequest(CanSDORequest* request);
    void handleResponse(const twai_message_t& message);
    void handleTimeout();
    void handleRetry();
    void finishCurrent();

    // SDO protocol helpers
    void sendReadSDO(uint16_t index, uint8_t subIndex);
    void sendWriteSDO(uint16_t index, uint8_t subIndex, uint32_t value);
};

#endif // CANSDOQUEUE_H
