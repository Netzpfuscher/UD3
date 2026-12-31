/*
 * Minimal single-threaded stand-in for the FreeRTOS API used by the compiled firmware files. There is no scheduler:
 * synth.c calls the task bodies itself once per tick. Semaphores always succeed (nothing runs concurrently), queues are
 * plain ring buffers, timers never fire.
 */
#include <stdlib.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"
#include "timers.h"
#include "stream_buffer.h"

static TickType_t currentTick;

void ud3synth_rtos_set_tick(TickType_t tick) {
    currentTick = tick;
}

void ud3synth_rtos_init(void) {
    currentTick = 0;
}

TickType_t xTaskGetTickCount(void) {
    return currentTick;
}

TickType_t xTaskGetTickCountFromISR(void) {
    return currentTick;
}

/* Tasks are not started: synth.c runs the task bodies it needs */
BaseType_t xTaskCreate(TaskFunction_t code, const char *const name, const configSTACK_DEPTH_TYPE depth, void *const params,
                       UBaseType_t priority, TaskHandle_t *const created) {
    (void) code; (void) name; (void) depth; (void) params; (void) priority;
    if (created) {
        *created = NULL;
    }
    return pdPASS;
}

void vTaskDelay(const TickType_t ticks) {
    (void) ticks;
}

void vTaskDelete(TaskHandle_t task) {
    (void) task;
}

void vTaskSuspendAll(void) {
}

BaseType_t xTaskResumeAll(void) {
    return pdFALSE;
}

void *pvPortMalloc(size_t size) {
    return malloc(size);
}

void vPortFree(void *ptr) {
    free(ptr);
}

size_t xPortGetFreeHeapSize(void) {
    return 1u << 20;
}

void vPortEnterCritical(void) {
}

void vPortExitCritical(void) {
}

void vPortYield(void) {
}

portBASE_TYPE xPortSetInterruptMask(void) {
    return 0;
}

void vPortClearInterruptMask(portBASE_TYPE mask) {
    (void) mask;
}

void vPortDisableInterrupts(void) {
}

void vPortEnableInterrupts(void) {
}

/* Queues, also used for semaphores and mutexes */
typedef struct {
    UBaseType_t length;
    UBaseType_t itemSize;
    UBaseType_t count;
    UBaseType_t head;
    uint8_t *data;
} ShimQueue;

QueueHandle_t xQueueGenericCreate(const UBaseType_t length, const UBaseType_t itemSize, const uint8_t type) {
    (void) type;
    ShimQueue *q = calloc(1, sizeof(ShimQueue));
    q->length = length;
    q->itemSize = itemSize;
    q->data = itemSize > 0 ? calloc(length, itemSize) : NULL;
    return (QueueHandle_t) q;
}

BaseType_t xQueueGenericSend(QueueHandle_t queue, const void *const item, TickType_t wait, const BaseType_t position) {
    (void) wait;
    ShimQueue *q = (ShimQueue *) queue;
    if (q->count >= q->length) {
        return errQUEUE_FULL;
    }
    if (q->itemSize > 0) {
        UBaseType_t index;
        if (position == queueSEND_TO_FRONT) {
            q->head = (q->head + q->length - 1) % q->length;
            index = q->head;
        } else {
            index = (q->head + q->count) % q->length;
        }
        memcpy(q->data + index * q->itemSize, item, q->itemSize);
    }
    ++q->count;
    return pdPASS;
}

BaseType_t xQueueGenericSendFromISR(QueueHandle_t queue, const void *const item, BaseType_t *const woken,
                                    const BaseType_t position) {
    if (woken) {
        *woken = pdFALSE;
    }
    return xQueueGenericSend(queue, item, 0, position);
}

BaseType_t xQueueReceive(QueueHandle_t queue, void *const buffer, TickType_t wait) {
    (void) wait;
    ShimQueue *q = (ShimQueue *) queue;
    if (q->count == 0) {
        return pdFALSE;
    }
    if (q->itemSize > 0) {
        memcpy(buffer, q->data + q->head * q->itemSize, q->itemSize);
        q->head = (q->head + 1) % q->length;
    }
    --q->count;
    return pdTRUE;
}

BaseType_t xQueueReceiveFromISR(QueueHandle_t queue, void *const buffer, BaseType_t *const woken) {
    if (woken) {
        *woken = pdFALSE;
    }
    return xQueueReceive(queue, buffer, 0);
}

BaseType_t xQueuePeek(QueueHandle_t queue, void *const buffer, TickType_t wait) {
    (void) wait;
    ShimQueue *q = (ShimQueue *) queue;
    if (q->count == 0) {
        return pdFALSE;
    }
    if (q->itemSize > 0) {
        memcpy(buffer, q->data + q->head * q->itemSize, q->itemSize);
    }
    return pdTRUE;
}

BaseType_t xQueueGenericReset(QueueHandle_t queue, BaseType_t newQueue) {
    (void) newQueue;
    ShimQueue *q = (ShimQueue *) queue;
    q->count = 0;
    q->head = 0;
    return pdPASS;
}

UBaseType_t uxQueueMessagesWaiting(const QueueHandle_t queue) {
    return ((ShimQueue *) queue)->count;
}

UBaseType_t uxQueueSpacesAvailable(const QueueHandle_t queue) {
    ShimQueue *q = (ShimQueue *) queue;
    return q->length - q->count;
}

void vQueueDelete(QueueHandle_t queue) {
    ShimQueue *q = (ShimQueue *) queue;
    free(q->data);
    free(q);
}

/* Nothing runs concurrently, so every semaphore and mutex can always be taken */
QueueHandle_t xQueueCreateMutex(const uint8_t type) {
    (void) type;
    return xQueueGenericCreate(1, 0, 0);
}

QueueHandle_t xQueueCreateCountingSemaphore(const UBaseType_t max, const UBaseType_t initial) {
    (void) initial;
    return xQueueGenericCreate(max, 0, 0);
}

BaseType_t xQueueSemaphoreTake(QueueHandle_t queue, TickType_t wait) {
    (void) queue; (void) wait;
    return pdTRUE;
}

BaseType_t xQueueTakeMutexRecursive(QueueHandle_t mutex, TickType_t wait) {
    (void) mutex; (void) wait;
    return pdTRUE;
}

BaseType_t xQueueGiveMutexRecursive(QueueHandle_t mutex) {
    (void) mutex;
    return pdTRUE;
}

BaseType_t xQueueGiveFromISR(QueueHandle_t queue, BaseType_t *const woken) {
    (void) queue;
    if (woken) {
        *woken = pdFALSE;
    }
    return pdTRUE;
}

/* Software timers never fire in the preview (the watchdog etc. are not needed) */
TimerHandle_t xTimerCreate(const char *const name, const TickType_t period, const UBaseType_t reload, void *const id,
                           TimerCallbackFunction_t callback) {
    (void) name; (void) period; (void) reload; (void) callback;
    return (TimerHandle_t) id;
}

BaseType_t xTimerGenericCommand(TimerHandle_t timer, const BaseType_t command, const TickType_t value,
                                BaseType_t *const woken, const TickType_t wait) {
    (void) timer; (void) command; (void) value; (void) wait;
    if (woken) {
        *woken = pdFALSE;
    }
    return pdPASS;
}

/* Stream buffers: only needed so tsk_min.c links; never used by the preview */
StreamBufferHandle_t xStreamBufferGenericCreate(size_t size, size_t trigger, BaseType_t isMessageBuffer) {
    (void) size; (void) trigger; (void) isMessageBuffer;
    return NULL;
}

size_t xStreamBufferSend(StreamBufferHandle_t buffer, const void *data, size_t length, TickType_t wait) {
    (void) buffer; (void) data; (void) wait;
    return length;
}

size_t xStreamBufferReceive(StreamBufferHandle_t buffer, void *data, size_t length, TickType_t wait) {
    (void) buffer; (void) data; (void) length; (void) wait;
    return 0;
}

size_t xStreamBufferBytesAvailable(StreamBufferHandle_t buffer) {
    (void) buffer;
    return 0;
}

size_t xStreamBufferSpacesAvailable(StreamBufferHandle_t buffer) {
    (void) buffer;
    return 0;
}

BaseType_t xStreamBufferReset(StreamBufferHandle_t buffer) {
    (void) buffer;
    return pdPASS;
}
