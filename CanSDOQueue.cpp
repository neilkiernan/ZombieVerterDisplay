#include "CanSDOQueue.h"
#include "CanSDO.h"
#include <math.h>

// SDO Command codes
#define SDO_READ           0x40
#define SDO_WRITE          0x23
#define SDO_RESPONSE_UPLOAD   0x43
#define SDO_RESPONSE_DOWNLOAD 0x60
#define SDO_ABORT          0x80

// ZOMBIE_NODE_ID and SDO_REP_ID_BASE are already defined in CanSDO.h

CanSDOQueue::CanSDOQueue()
    : state(IDLE)
    , stateStartTime(0)
    , nextRequestId(1)
    , currentRequest(nullptr)
    , mutex(nullptr)
    , completedRequests(0)
    , failedRequests(0)
    , timeoutRequests(0)
{
}

void CanSDOQueue::Setup() {
    if (mutex == nullptr) {
        mutex = xSemaphoreCreateRecursiveMutex();
    }
    Serial.println("CanSDOQueue initialized");
}

void CanSDOQueue::lock() {
    if (mutex) xSemaphoreTakeRecursive(mutex, portMAX_DELAY);
}

void CanSDOQueue::unlock() {
    if (mutex) xSemaphoreGiveRecursive(mutex);
}

uint32_t CanSDOQueue::ToFixedPoint(double value) {
    return (uint32_t)(int32_t)lround(value * 32.0);
}

void CanSDOQueue::Loop() {
    lock();
    processQueue();
    unlock();
}

CanSDORequest* CanSDOQueue::makeRequest(CanSDORequest::Type type, int paramId) {
    CanSDORequest* request = new CanSDORequest();
    request->type = type;
    request->state = CanSDORequest::PENDING;
    request->index = SDO_INDEX_PARAM_UID | (paramId >> 8);
    request->subIndex = paramId & 0xFF;
    request->requestTime = millis();
    return request;
}

bool CanSDOQueue::enqueue(CanSDORequest* request) {
    lock();
    if (pendingRequests.size() >= MAX_QUEUE_DEPTH) {
        unlock();
        delete request;
        return false;
    }
    request->requestId = nextRequestId++;
    pendingRequests.push(request);
    unlock();
    return true;
}

bool CanSDOQueue::ReadValue(int paramId, std::function<void(bool, int32_t)> callback) {
    CanSDORequest* request = makeRequest(CanSDORequest::READ, paramId);
    request->readCallback = callback;
    return enqueue(request);
}

bool CanSDOQueue::WriteValue(int paramId, double value, std::function<void(int)> callback) {
    CanSDORequest* request = makeRequest(CanSDORequest::WRITE, paramId);
    request->writeValue = ToFixedPoint(value);
    request->writeCallback = callback;
    return enqueue(request);
}

bool CanSDOQueue::ReadValueBlocking(int paramId, int32_t &rawValue, uint16_t timeoutMs) {
    CanSDORequest* request = makeRequest(CanSDORequest::READ, paramId);
    request->callerOwned = true;

    lock();
    size_t ahead = GetQueueDepth();
    unlock();
    if (timeoutMs == 0) {
        timeoutMs = (uint16_t)min((uint32_t)60000, (uint32_t)WORST_CASE_MS * (ahead + 1) + 100);
    }
    if (!enqueue(request)) {
        return false;  // queue full, request already deleted
    }

    unsigned long start = millis();
    while (true) {
        Loop();

        lock();
        CanSDORequest::State st = request->state;
        if (st == CanSDORequest::COMPLETED || st == CanSDORequest::FAILED || st == CanSDORequest::TIMEOUT) {
            bool ok = (st == CanSDORequest::COMPLETED);
            if (ok) rawValue = request->readValue;
            delete request;  // queue has already dropped its pointer (finishCurrent)
            unlock();
            return ok;
        }
        if (millis() - start >= timeoutMs) {
            request->abandoned = true;  // queue deletes it when it gets to it
            unlock();
            return false;
        }
        unlock();
        delay(1);
    }
}

int CanSDOQueue::WriteValueBlocking(int paramId, double value, uint16_t timeoutMs) {
    CanSDORequest* request = makeRequest(CanSDORequest::WRITE, paramId);
    request->writeValue = ToFixedPoint(value);
    request->callerOwned = true;

    lock();
    size_t ahead = GetQueueDepth();
    unlock();
    if (timeoutMs == 0) {
        timeoutMs = (uint16_t)min((uint32_t)60000, (uint32_t)WORST_CASE_MS * (ahead + 1) + 100);
    }
    if (!enqueue(request)) {
        return 3;  // CommError
    }

    unsigned long start = millis();
    while (true) {
        Loop();

        lock();
        CanSDORequest::State st = request->state;
        if (st == CanSDORequest::COMPLETED || st == CanSDORequest::FAILED || st == CanSDORequest::TIMEOUT) {
            int result = (st == CanSDORequest::COMPLETED) ? 0 : (st == CanSDORequest::FAILED ? request->writeResult : 3);
            delete request;
            unlock();
            return result;
        }
        if (millis() - start >= timeoutMs) {
            request->abandoned = true;
            unlock();
            return 3;  // CommError
        }
        unlock();
        delay(1);
    }
}

// Called with the lock held once currentRequest has reached COMPLETED/FAILED/TIMEOUT.
void CanSDOQueue::finishCurrent() {
    CanSDORequest* req = currentRequest;
    currentRequest = nullptr;
    state = IDLE;
    if (!req) return;

    if (!req->abandoned) {
        if (req->type == CanSDORequest::READ && req->readCallback) {
            req->readCallback(req->state == CanSDORequest::COMPLETED, req->readValue);
        } else if (req->type == CanSDORequest::WRITE && req->writeCallback) {
            int result = (req->state == CanSDORequest::COMPLETED) ? 0 : (req->state == CanSDORequest::FAILED ? req->writeResult : 3);
            req->writeCallback(result);
        }
    }

    // A blocking caller that is still waiting deletes its own request.
    if (!req->callerOwned || req->abandoned) {
        delete req;
    }
}

void CanSDOQueue::processQueue() {
    unsigned long now = millis();

    switch (state) {
        case WAITING_FOR_RESPONSE: {
            twai_message_t inMessage;

            while (currentRequest && twai_receive(&inMessage, pdMS_TO_TICKS(0)) == ESP_OK) {
                if (inMessage.identifier == (SDO_REP_ID_BASE | ZOMBIE_NODE_ID) && inMessage.data_length_code == 8) {
                    uint16_t responseIndex = inMessage.data[1] | (inMessage.data[2] << 8);
                    uint8_t responseSubIndex = inMessage.data[3];

                    if (responseIndex == currentRequest->index &&
                        responseSubIndex == currentRequest->subIndex) {
                        handleResponse(inMessage);
                        if (currentRequest->state != CanSDORequest::IN_PROGRESS) {
                            finishCurrent();
                        }
                        return;
                    }
                }
            }

            if (now - stateStartTime >= REQUEST_TIMEOUT_MS) {
                handleTimeout();
            }
            break;
        }

        case RETRY_DELAY:
            if (now - stateStartTime >= RETRY_DELAY_MS) {
                handleRetry();
            }
            break;

        case IDLE:
            // Process next pending request, dropping any a blocking caller gave up on
            while (!pendingRequests.empty()) {
                CanSDORequest* next = pendingRequests.front();
                pendingRequests.pop();
                if (next->abandoned) {
                    delete next;
                    continue;
                }
                currentRequest = next;
                sendRequest(currentRequest);
                state = WAITING_FOR_RESPONSE;
                stateStartTime = now;
                break;
            }
            break;
    }
}

void CanSDOQueue::sendRequest(CanSDORequest* request) {
    if (!request) return;

    if (request->type == CanSDORequest::READ) {
        sendReadSDO(request->index, request->subIndex);
    } else {
        sendWriteSDO(request->index, request->subIndex, request->writeValue);
    }

    request->state = CanSDORequest::IN_PROGRESS;
}

void CanSDOQueue::sendReadSDO(uint16_t index, uint8_t subIndex) {
    twai_message_t outMessage = {};
    outMessage.extd = false;
    outMessage.identifier = 0x600 | ZOMBIE_NODE_ID;
    outMessage.data_length_code = 8;
    outMessage.data[0] = SDO_READ;
    outMessage.data[1] = index & 0xFF;
    outMessage.data[2] = (index >> 8) & 0xFF;
    outMessage.data[3] = subIndex;

    twai_transmit(&outMessage, pdMS_TO_TICKS(10));
}

void CanSDOQueue::sendWriteSDO(uint16_t index, uint8_t subIndex, uint32_t value) {
    twai_message_t outMessage = {};
    outMessage.extd = false;
    outMessage.identifier = 0x600 | ZOMBIE_NODE_ID;
    outMessage.data_length_code = 8;
    outMessage.data[0] = SDO_WRITE;
    outMessage.data[1] = index & 0xFF;
    outMessage.data[2] = (index >> 8) & 0xFF;
    outMessage.data[3] = subIndex;
    memcpy(&outMessage.data[4], &value, 4);

    twai_transmit(&outMessage, pdMS_TO_TICKS(10));
}

void CanSDOQueue::handleResponse(const twai_message_t& message) {
    if (!currentRequest) return;

    uint8_t command = message.data[0];

    if (command == SDO_RESPONSE_UPLOAD && currentRequest->type == CanSDORequest::READ) {
        int32_t v;
        memcpy(&v, &message.data[4], 4);
        currentRequest->readValue = v;
        currentRequest->state = CanSDORequest::COMPLETED;
        currentRequest->responseTime = millis();
        completedRequests++;

    } else if (command == SDO_RESPONSE_DOWNLOAD && currentRequest->type == CanSDORequest::WRITE) {
        currentRequest->writeResult = 0;  // Ok
        currentRequest->state = CanSDORequest::COMPLETED;
        currentRequest->responseTime = millis();
        completedRequests++;

    } else if (command == SDO_ABORT) {
        uint32_t abortCode;
        memcpy(&abortCode, &message.data[4], 4);
        currentRequest->writeResult = (abortCode == SDO_ERR_RANGE) ? 1 : 2;  // ValueOutOfRange : UnknownIndex
        currentRequest->state = CanSDORequest::FAILED;
        failedRequests++;
    }
    // Anything else (e.g. a stale reply of the wrong type) is ignored; the request stays in progress.
}

void CanSDOQueue::handleTimeout() {
    if (!currentRequest) {
        state = IDLE;
        return;
    }

    if (currentRequest->retryCount < MAX_RETRIES && !currentRequest->abandoned) {
        state = RETRY_DELAY;
        stateStartTime = millis();
    } else {
        currentRequest->state = CanSDORequest::TIMEOUT;
        timeoutRequests++;
        finishCurrent();
    }
}

void CanSDOQueue::handleRetry() {
    if (!currentRequest) {
        state = IDLE;
        return;
    }

    currentRequest->retryCount++;
    sendRequest(currentRequest);
    state = WAITING_FOR_RESPONSE;
    stateStartTime = millis();
}

size_t CanSDOQueue::GetQueueDepth() {
    lock();
    size_t depth = pendingRequests.size() + (currentRequest ? 1 : 0);
    unlock();
    return depth;
}

bool CanSDOQueue::IsBusy() {
    lock();
    bool busy = state != IDLE || currentRequest != nullptr || !pendingRequests.empty();
    unlock();
    return busy;
}

void CanSDOQueue::ClearQueue() {
    lock();
    while (!pendingRequests.empty()) {
        CanSDORequest* req = pendingRequests.front();
        pendingRequests.pop();
        if (req->callerOwned && !req->abandoned) {
            req->state = CanSDORequest::TIMEOUT;  // waiting caller sees it and deletes it
        } else {
            delete req;
        }
    }

    if (currentRequest) {
        currentRequest->state = CanSDORequest::TIMEOUT;
        CanSDORequest* req = currentRequest;
        currentRequest = nullptr;
        if (!req->callerOwned || req->abandoned) delete req;
    }

    state = IDLE;
    unlock();
}

uint32_t CanSDOQueue::GetCompletedRequests() {
    return completedRequests;
}

uint32_t CanSDOQueue::GetFailedRequests() {
    return failedRequests;
}

uint32_t CanSDOQueue::GetTimeoutRequests() {
    return timeoutRequests;
}
