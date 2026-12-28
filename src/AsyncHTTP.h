#ifndef ASYNC_HTTP_H
#define ASYNC_HTTP_H

#include <Arduino.h>
#include <queue>
#include <utility>
#include <limits.h>
#include <errno.h>
#include <ctype.h>
#include "AsyncHTTPTypes.h"

#if defined(ESP8266)
    #include <ESP8266WiFi.h>
    #include <WiFiClient.h>
    #include <WiFiClientSecure.h>
    #include <WiFiClientSecureBearSSL.h>
    using SecureClient = BearSSL::WiFiClientSecure;
#elif defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
    #include <WiFi.h>
    #include <WiFiClient.h>
    #include <WiFiClientSecure.h>
    #include <freertos/FreeRTOS.h>
    #include <freertos/task.h>
    #include <freertos/semphr.h>
    using SecureClient = WiFiClientSecure;
#else
    #error "Platform not supported! Only ESP8266 and ESP32 are supported."
#endif

#ifdef LOG_ASYNC_HTTP
#undef LOG_ASYNC_HTTP
#endif

#if defined(DEBUG) || defined(HTTP_DEBUG)
    #define LOG_ASYNC_HTTP(func, ...) Serial.func(__VA_ARGS__)
#else
    #define LOG_ASYNC_HTTP(func, ...) ;
#endif

class AsyncHTTP {
public:
    // Конструктор: на ESP32 параметр useTask=true запускает конечный автомат
    // в отдельной фоновой задаче FreeRTOS (на ESP8266 tick() вызывается в loop)
    AsyncHTTP(bool useTask = false) : _clientHttp(), _clientHttps() {
#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
        _useTask = useTask;
        _queueMutex = xSemaphoreCreateMutex();
        _taskDoneSem = xSemaphoreCreateBinary();
#else
        (void)useTask;
#endif
#if defined(ESP8266)
        _clientHttps.setInsecure();
        _clientHttps.setBufferSizes(_rxBufferSize, _txBufferSize);
#elif defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
        _clientHttps.setInsecure();
#endif
    }

    ~AsyncHTTP() {
        stop();
#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
        if (!_taskAlive) {
            if (_queueMutex) {
                vSemaphoreDelete(_queueMutex);
                _queueMutex = nullptr;
            }
            if (_taskDoneSem) {
                vSemaphoreDelete(_taskDoneSem);
                _taskDoneSem = nullptr;
            }
        }
#endif
    }

    // Инициализация и запуск библиотеки (и фоновой задачи FreeRTOS на ESP32)
#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
    bool begin(BaseType_t core = 1, uint32_t stackSize = 8192, UBaseType_t priority = 1) {
        if (!_queueMutex) _queueMutex = xSemaphoreCreateMutex();
        if (!_taskDoneSem) _taskDoneSem = xSemaphoreCreateBinary();

        if (_useTask && _taskAlive) {
            _started = true;
            return true; // Уже запущена
        }

        _started = true;
        _stopRequested = false;
        _closeRequested = false;
        _state = STATE_IDLE;
        _lastError = ASYNC_HTTP_OK;

        if (_useTask) {
            if (_taskDoneSem) {
                xSemaphoreTake(_taskDoneSem, 0);
            }
            _running = true;
            _taskAlive = true;
            BaseType_t res = xTaskCreatePinnedToCore(
                _taskWorker,
                "AsyncHttpTask",
                stackSize,
                this,
                priority,
                &_taskHandle,
                core
            );
            if (res != pdPASS) {
                _running = false;
                _taskAlive = false;
                _taskHandle = nullptr;
                return false;
            }
        }
        return true;
    }
#else
    bool begin(int core = 1, uint32_t stackSize = 8192, int priority = 1) {
        (void)core; (void)stackSize; (void)priority;
        _started = true;
        _stopRequested = false;
        _closeRequested = false;
        _state = STATE_IDLE;
        _lastError = ASYNC_HTTP_OK;
        return true;
    }
#endif

    // Остановка всех сетевых операций, очистка очереди и закрытие соединений
    void stop() {
        _started = false;
        _stopRequested = true;
        _closeRequested = true;

#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
        if (_useTask && _taskAlive) {
            _running = false;
            // Если stop() вызван из колбэка внутри самой задачи воркера — не ждём себя
            if (xTaskGetCurrentTaskHandle() == _taskHandle) {
                _clearQueue();
                return;
            }
            // Безопасно ждём штатного завершения воркера без опасного vTaskDelete()
            uint32_t waitMs = _defaultTimeoutMs + 2000UL;
            if (waitMs < 3000UL) waitMs = 3000UL;
            if (_taskDoneSem) {
                xSemaphoreTake(_taskDoneSem, pdMS_TO_TICKS(waitMs));
            } else {
                uint32_t start = millis();
                while (_taskAlive && (millis() - start) < waitMs) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                }
            }
            // Очищаем очередь, если что-то добавили параллельно
            _clearQueue();
            if (!_taskAlive) {
                _closeAllClients();
                _resetActiveRequestBuffers();
                _state = STATE_IDLE;
            }
            return;
        }
#endif

        _closeAllClients();

        AsyncHttpCallback activeCb = nullptr;
        if (_state != STATE_IDLE) {
            if (!_inCallback) {
                activeCb = std::move(_currentReq.callback);
            }
            _resetActiveRequestBuffers();
            _state = STATE_IDLE;
        }

        if (activeCb) {
            AsyncHttpResponse r;
            r.code = ASYNC_HTTP_ERR_CANCELLED;
            _lastError = ASYNC_HTTP_ERR_CANCELLED;
            activeCb(r);
        }

        _clearQueue();
    }

    // Неблокирующий шаг конечного автомата.
    // На ESP8266 обязательно вызывается в loop().
    // На ESP32 при useTask=true вызывается автоматически воркером FreeRTOS
    // (вызов из loop() безопасен и игнорируется).
    void tick() {
#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
        if (_useTask && _taskAlive) return;
#endif
        _tickInternal();
    }

    // --- Методы отправки HTTP-запросов ---

    // Асинхронный GET запрос (String)
    bool get(const String& url, AsyncHttpCallback cb = nullptr) {
        AsyncHttpRequest req;
        req.method = ASYNC_HTTP_GET;
        req.url = url;
        req.callback = cb;
        return _enqueueRequest(req);
    }

    // Асинхронный GET запрос (const char*)
    bool get(const char* url, AsyncHttpCallback cb = nullptr) {
        return get(String(url), cb);
    }

    // Асинхронный POST запрос (String)
    bool post(const String& url, const String& payload,
              const char* contentType = "application/x-www-form-urlencoded",
              AsyncHttpCallback cb = nullptr) {
        AsyncHttpRequest req;
        req.method = ASYNC_HTTP_POST;
        req.url = url;
        req.payload = payload;
        req.contentType = contentType ? String(contentType) : String();
        req.callback = cb;
        return _enqueueRequest(req);
    }

    // Асинхронный POST запрос (String, contentType по умолчанию)
    bool post(const String& url, const String& payload, AsyncHttpCallback cb) {
        return post(url, payload, "application/x-www-form-urlencoded", cb);
    }

    // Асинхронный POST запрос (const char*)
    bool post(const char* url, const char* payload,
              const char* contentType = "application/x-www-form-urlencoded",
              AsyncHttpCallback cb = nullptr) {
        return post(String(url), String(payload), contentType, cb);
    }

    // Асинхронный POST запрос (const char*, contentType по умолчанию)
    bool post(const char* url, const char* payload, AsyncHttpCallback cb) {
        return post(String(url), String(payload), "application/x-www-form-urlencoded", cb);
    }

    // Асинхронный PUT запрос (String)
    bool put(const String& url, const String& payload,
             const char* contentType = "application/x-www-form-urlencoded",
             AsyncHttpCallback cb = nullptr) {
        AsyncHttpRequest req;
        req.method = ASYNC_HTTP_PUT;
        req.url = url;
        req.payload = payload;
        req.contentType = contentType ? String(contentType) : String();
        req.callback = cb;
        return _enqueueRequest(req);
    }

    // Асинхронный PUT запрос (String, contentType по умолчанию)
    bool put(const String& url, const String& payload, AsyncHttpCallback cb) {
        return put(url, payload, "application/x-www-form-urlencoded", cb);
    }

    // Асинхронный PUT запрос (const char*)
    bool put(const char* url, const char* payload,
             const char* contentType = "application/x-www-form-urlencoded",
             AsyncHttpCallback cb = nullptr) {
        return put(String(url), String(payload), contentType, cb);
    }

    // Асинхронный PUT запрос (const char*, contentType по умолчанию)
    bool put(const char* url, const char* payload, AsyncHttpCallback cb) {
        return put(String(url), String(payload), "application/x-www-form-urlencoded", cb);
    }

    // Асинхронный PATCH запрос (String)
    bool patch(const String& url, const String& payload,
               const char* contentType = "application/x-www-form-urlencoded",
               AsyncHttpCallback cb = nullptr) {
        AsyncHttpRequest req;
        req.method = ASYNC_HTTP_PATCH;
        req.url = url;
        req.payload = payload;
        req.contentType = contentType ? String(contentType) : String();
        req.callback = cb;
        return _enqueueRequest(req);
    }

    // Асинхронный PATCH запрос (String, contentType по умолчанию)
    bool patch(const String& url, const String& payload, AsyncHttpCallback cb) {
        return patch(url, payload, "application/x-www-form-urlencoded", cb);
    }

    // Асинхронный PATCH запрос (const char*)
    bool patch(const char* url, const char* payload,
               const char* contentType = "application/x-www-form-urlencoded",
               AsyncHttpCallback cb = nullptr) {
        return patch(String(url), String(payload), contentType, cb);
    }

    // Асинхронный PATCH запрос (const char*, contentType по умолчанию)
    bool patch(const char* url, const char* payload, AsyncHttpCallback cb) {
        return patch(String(url), String(payload), "application/x-www-form-urlencoded", cb);
    }

    // Асинхронный DELETE запрос без тела (String)
    bool del(const String& url, AsyncHttpCallback cb = nullptr) {
        AsyncHttpRequest req;
        req.method = ASYNC_HTTP_DELETE;
        req.url = url;
        req.callback = cb;
        return _enqueueRequest(req);
    }

    // Асинхронный DELETE запрос без тела (const char*)
    bool del(const char* url, AsyncHttpCallback cb = nullptr) {
        return del(String(url), cb);
    }

    // Асинхронный DELETE запрос с телом (String)
    bool del(const String& url, const String& payload,
             const char* contentType = "application/x-www-form-urlencoded",
             AsyncHttpCallback cb = nullptr) {
        AsyncHttpRequest req;
        req.method = ASYNC_HTTP_DELETE;
        req.url = url;
        req.payload = payload;
        req.contentType = contentType ? String(contentType) : String();
        req.callback = cb;
        return _enqueueRequest(req);
    }

    // Асинхронный DELETE запрос с телом (String, contentType по умолчанию)
    bool del(const String& url, const String& payload, AsyncHttpCallback cb) {
        return del(url, payload, "application/x-www-form-urlencoded", cb);
    }

    // Асинхронный DELETE запрос с телом (const char*)
    bool del(const char* url, const char* payload,
             const char* contentType = "application/x-www-form-urlencoded",
             AsyncHttpCallback cb = nullptr) {
        return del(String(url), String(payload), contentType, cb);
    }

    // Асинхронный DELETE запрос с телом (const char*, contentType по умолчанию)
    bool del(const char* url, const char* payload, AsyncHttpCallback cb) {
        return del(String(url), String(payload), "application/x-www-form-urlencoded", cb);
    }

    // Асинхронный HEAD запрос (String)
    bool head(const String& url, AsyncHttpCallback cb = nullptr) {
        AsyncHttpRequest req;
        req.method = ASYNC_HTTP_HEAD;
        req.url = url;
        req.callback = cb;
        return _enqueueRequest(req);
    }

    // Асинхронный HEAD запрос (const char*)
    bool head(const char* url, AsyncHttpCallback cb = nullptr) {
        return head(String(url), cb);
    }

    // Универсальный асинхронный запрос с расширенными параметрами и заголовками
    bool send(const AsyncHttpRequest& req) {
        return _enqueueRequest(req);
    }

    // --- Настройки и конфигурация ---

    // Установка таймаута ожидания и чтения (в миллисекундах, по умолчанию 10000)
    void setTimeout(uint32_t timeoutMs) {
        _defaultTimeoutMs = timeoutMs;
    }

    // Настройка постоянного соединения HTTP Keep-Alive.
    // 0 (или false) — выключено (Connection: close, сокет закрывается сразу).
    // > 0 (или true) — включено, задаёт таймаут ожидания повторных запросов в секундах (максимум 10 сек).
    void setKeepAlive(uint8_t seconds = 10) {
        if (seconds == 0) {
            _keepAliveTimeoutSec = 0;
            closeConnection();
        } else if (seconds == 1) {
            // Поддержка вызова setKeepAlive(true) -> 10 секунд по умолчанию
            _keepAliveTimeoutSec = 10;
        } else {
            // Ограничиваем максимум 10 секундами
            _keepAliveTimeoutSec = (seconds > 10) ? 10 : seconds;
        }
    }

    // Безопасное закрытие активного соединения (освобождение TCP сокета и TLS буферов).
    // Если запрос в процессе выполнения или работает фоновая задача, закрытие откладывается до завершения шага FSM.
    void closeConnection() {
        _closeRequested = true;
#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
        if (_useTask && _taskAlive) {
            return;
        }
#endif
        if (_state == STATE_IDLE) {
            _closeAllClients();
            _closeRequested = false;
        }
    }

    // Настройка автоматического перехода по перенаправлениям (301, 302, 303, 307, 308)
    void setFollowRedirects(bool enable, uint8_t maxRedirects = 3) {
        _followRedirects = enable;
        _maxRedirects = maxRedirects;
    }

    // Максимальный размер тела ответа для защиты кучи от переполнения (по умолчанию 16 КБ)
    void setMaxBodySize(size_t maxBytes) {
        _maxBodySize = maxBytes;
    }

    // Максимальный размер очереди исходящих запросов
    void setMaxQueueSize(size_t sz) {
        _maxQueueSize = sz;
    }

    // Настройка буферов BearSSL для ESP8266 (rx, tx). По умолчанию 2048, 512.
    void setBufferSizes(uint16_t rx, uint16_t tx) {
        _rxBufferSize = rx;
        _txBufferSize = tx;
#if defined(ESP8266)
        _clientHttps.setBufferSizes(_rxBufferSize, _txBufferSize);
#endif
    }

    // --- Статус и диагностика ---

    // Занят ли клиент выполнением запроса
    bool isBusy() const {
        return (_state != STATE_IDLE || !_isQueueEmpty());
    }

    // Свободен ли клиент для новых запросов
    bool isIdle() const {
        return (_state == STATE_IDLE && _isQueueEmpty());
    }

    // Текущее количество запросов в очереди
    size_t getQueueSize() const {
        _lock();
        size_t sz = _queue.size();
        _unlock();
        return sz;
    }

    // Код последней ошибки
    AsyncHttpError getLastError() const {
        return _lastError;
    }

    // Текстовое описание последней ошибки
    String getLastErrorString() const {
        AsyncHttpResponse r;
        r.code = _lastError;
        return r.errorString();
    }

private:
    static constexpr size_t MAX_HEADER_LINE_LEN = 2048;
    static constexpr size_t MAX_HEADER_COUNT = 64;
    static constexpr size_t MAX_CHUNK_LINE_LEN = 256;
    static constexpr size_t MAX_BYTES_PER_TICK = 1024;

    enum State {
        STATE_IDLE,
        STATE_CONNECTING,
        STATE_SENDING,
        STATE_WAIT_HEADERS,
        STATE_READ_HEADERS,
        STATE_READ_BODY
    };

    enum ChunkState {
        CHUNK_STATE_SIZE,
        CHUNK_STATE_DATA,
        CHUNK_STATE_CRLF,
        CHUNK_STATE_TRAILERS
    };

    WiFiClient _clientHttp;
    SecureClient _clientHttps;
    Client* _activeClient = nullptr;

    std::queue<AsyncHttpRequest> _queue;
    volatile size_t _maxQueueSize = 16;
    AsyncHttpRequest _currentReq;
    ParsedUrl _currentUrl;
    AsyncHttpResponse _response;

    volatile State _state = STATE_IDLE;
    ChunkState _chunkState = CHUNK_STATE_SIZE;
    size_t _chunkRemaining = 0;
    String _chunkLine;

    String _headerLine;
    int _httpStatusCode = 0;
    long _contentLength = -1;
    bool _isChunked = false;
    bool _connectionClose = false;
    bool _isHttp10 = false;
    bool _hasExplicitKeepAlive = false;
    bool _gotStatusLine = false;
    bool _gotAnyHeaderByte = false;
    bool _reusedKeepAlive = false;
    bool _inCallback = false;
    String _location;

    uint32_t _stateStartTime = 0;
    volatile uint32_t _defaultTimeoutMs = 10000;
    uint32_t _timeoutMs = 10000;
    volatile size_t _maxBodySize = 16384;

    volatile uint8_t _keepAliveTimeoutSec = 10;
    uint32_t _idleStartTime = 0;
    volatile bool _followRedirects = true;
    volatile uint8_t _maxRedirects = 3;

    String _connectedHost;
    uint16_t _connectedPort = 0;
    bool _connectedIsHttps = false;

    volatile bool _started = false;
    volatile bool _closeRequested = false;
    volatile bool _stopRequested = false;
    volatile AsyncHttpError _lastError = ASYNC_HTTP_OK;

    uint16_t _rxBufferSize = 2048;
    uint16_t _txBufferSize = 512;

#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
    bool _useTask = false;
    volatile bool _running = false;
    volatile bool _taskAlive = false;
    TaskHandle_t _taskHandle = nullptr;
    mutable SemaphoreHandle_t _queueMutex = nullptr;
    SemaphoreHandle_t _taskDoneSem = nullptr;

    void _lock() const {
        if (_queueMutex) {
            xSemaphoreTake(_queueMutex, portMAX_DELAY);
        }
    }
    void _unlock() const {
        if (_queueMutex) {
            xSemaphoreGive(_queueMutex);
        }
    }

    static void _taskWorker(void* param) {
        AsyncHTTP* self = static_cast<AsyncHTTP*>(param);
        TickType_t activeDelay = pdMS_TO_TICKS(1);
        if (activeDelay == 0) activeDelay = 1;
        TickType_t idleDelay = pdMS_TO_TICKS(10);
        if (idleDelay == 0) idleDelay = 1;

        while (self->_running) {
            self->_tickInternal();
            if (!self->_running) break;
            if (self->isIdle()) {
                vTaskDelay(idleDelay);
            } else {
                vTaskDelay(activeDelay);
            }
        }

        // Штатное завершение: закрываем сокеты и отменяем активный запрос
        self->_closeAllClients();
        AsyncHttpCallback activeCb = nullptr;
        if (self->_state != STATE_IDLE) {
            activeCb = std::move(self->_currentReq.callback);
            self->_resetActiveRequestBuffers();
            self->_state = STATE_IDLE;
        }
        if (activeCb) {
            AsyncHttpResponse r;
            r.code = ASYNC_HTTP_ERR_CANCELLED;
            self->_lastError = ASYNC_HTTP_ERR_CANCELLED;
            activeCb(r);
        }
        self->_clearQueue();

        self->_taskHandle = nullptr;
        self->_taskAlive = false;
        if (self->_taskDoneSem) {
            xSemaphoreGive(self->_taskDoneSem);
        }
        vTaskDelete(NULL);
    }
#else
    void _lock() const {}
    void _unlock() const {}
#endif

    void _closeActiveClient() {
        if (_activeClient) {
            _activeClient->stop();
        }
        _activeClient = nullptr;
        _connectedHost = "";
        _connectedPort = 0;
        _connectedIsHttps = false;
    }

    void _closeAllClients() {
        _clientHttp.stop();
        _clientHttps.stop();
        _activeClient = nullptr;
        _connectedHost = "";
        _connectedPort = 0;
        _connectedIsHttps = false;
    }

    void _resetActiveRequestBuffers() {
        _response = AsyncHttpResponse();
        _currentReq = AsyncHttpRequest();
        _headerLine = String();
        _chunkLine = String();
        _location = String();
        _reusedKeepAlive = false;
        _httpStatusCode = 0;
        _contentLength = -1;
        _isChunked = false;
        _connectionClose = false;
        _isHttp10 = false;
        _hasExplicitKeepAlive = false;
        _gotStatusLine = false;
        _gotAnyHeaderByte = false;
    }

    void _resetHeaderParseState() {
        _response = AsyncHttpResponse();
        _headerLine = "";
        _httpStatusCode = 0;
        _contentLength = -1;
        _isChunked = false;
        _connectionClose = false;
        _isHttp10 = false;
        _hasExplicitKeepAlive = false;
        _gotStatusLine = false;
        _gotAnyHeaderByte = false;
        _location = "";
    }

    bool _isQueueEmpty() const {
        _lock();
        bool empty = _queue.empty();
        _unlock();
        return empty;
    }

    void _clearQueue() {
        // Переносим очередь под мьютексом, а колбэки вызываем строго ВНЕ мьютекса
        std::queue<AsyncHttpRequest> pending;
        _lock();
        std::swap(pending, _queue);
        _unlock();

        while (!pending.empty()) {
            AsyncHttpRequest req = std::move(pending.front());
            pending.pop();
            if (req.callback) {
                AsyncHttpResponse r;
                r.code = ASYNC_HTTP_ERR_CANCELLED;
                req.callback(r);
            }
        }
    }

    void _setError(AsyncHttpError err) {
        _lastError = err;
        _response.code = err;
    }

    bool _enqueueRequest(const AsyncHttpRequest& req) {
        if (!_started) {
            if (!begin()) {
                return false;
            }
        }
        _lock();
        if (_queue.size() >= _maxQueueSize) {
            _unlock();
            LOG_ASYNC_HTTP(println, F("[AsyncHTTP] Queue full! Dropping request."));
            if (req.callback) {
                AsyncHttpResponse errRes;
                errRes.code = ASYNC_HTTP_ERR_QUEUE_FULL;
                req.callback(errRes);
            }
            return false;
        }
        _queue.push(req);
        _unlock();
        return true;
    }

    void _tickInternal() {
        if (!_started) return;

        if (WiFi.status() != WL_CONNECTED) {
            if (_state != STATE_IDLE) {
                _setError(ASYNC_HTTP_ERR_NO_WIFI);
                _closeActiveClient();
                _finishRequest();
            } else if (_activeClient) {
                _closeAllClients();
            }
            return;
        }

        switch (_state) {
            case STATE_IDLE:
                _handleIdleState();
                break;

            case STATE_CONNECTING:
                _handleConnecting();
                break;

            case STATE_SENDING:
                _handleSending();
                break;

            case STATE_WAIT_HEADERS:
                _handleWaitHeaders();
                break;

            case STATE_READ_HEADERS:
                _handleReadHeaders();
                break;

            case STATE_READ_BODY:
                if (_isChunked) {
                    _handleReadBodyChunked();
                } else if (_contentLength >= 0) {
                    _handleReadBodyContentLength();
                } else {
                    _handleReadBodyEof();
                }
                break;
        }
    }

    void _handleIdleState() {
        if (_closeRequested) {
            _closeAllClients();
            _closeRequested = false;
        } else if (_activeClient) {
            if (_keepAliveTimeoutSec == 0 || !_activeClient->connected()) {
                _closeActiveClient();
            } else if (millis() - _idleStartTime >= (uint32_t)_keepAliveTimeoutSec * 1000UL) {
                LOG_ASYNC_HTTP(printf_P, PSTR("[AsyncHTTP] Keep-Alive idle timeout (%u s). Closing socket.\n"),
                               (unsigned)_keepAliveTimeoutSec);
                _closeActiveClient();
            }
        }
        _processQueue();
    }

    void _processQueue() {
        if (_state != STATE_IDLE || !_started) return;

        _lock();
        if (_queue.empty()) {
            _unlock();
            return;
        }
        _currentReq = std::move(_queue.front());
        _queue.pop();
        _unlock();

        _startRequest();
    }

    void _startRequest() {
        _lastError = ASYNC_HTTP_OK;
        _reusedKeepAlive = false;

        _currentUrl = ParsedUrl::parse(_currentReq.url);
        if (!_currentUrl.valid) {
            LOG_ASYNC_HTTP(printf_P, PSTR("[AsyncHTTP] Invalid URL: %s\n"), _currentReq.url.c_str());
            _setError(ASYNC_HTTP_ERR_INVALID_URL);
            _finishRequest();
            return;
        }

        _timeoutMs = (_currentReq.customTimeout > 0) ? _currentReq.customTimeout : _defaultTimeoutMs;

        // Проверяем, можно ли переиспользовать ТЕКУЩЕЕ открытое соединение Keep-Alive
        // (до переключения _activeClient, чтобы не потерять открытый TLS/TCP сокет при смене HTTP <-> HTTPS)
        bool canReuse = (_keepAliveTimeoutSec > 0 &&
                         !_closeRequested &&
                         _activeClient != nullptr &&
                         _activeClient->connected() &&
                         _activeClient->available() == 0 &&
                         _connectedHost == _currentUrl.host &&
                         _connectedPort == _currentUrl.port &&
                         _connectedIsHttps == _currentUrl.isHttps);

        if (canReuse) {
            LOG_ASYNC_HTTP(printf_P, PSTR("[AsyncHTTP] Reusing Keep-Alive connection to %s:%u\n"),
                           _currentUrl.host.c_str(), _currentUrl.port);
            _activeClient->setTimeout(_timeoutMs);
            _reusedKeepAlive = true;
            _state = STATE_SENDING;
            _stateStartTime = millis();
        } else {
            // Сначала закрываем старое соединение (включая возможный TLS-сокет)
            _closeAllClients();
            _closeRequested = false;

            if (_currentUrl.isHttps) {
                _activeClient = &_clientHttps;
            } else {
                _activeClient = &_clientHttp;
            }
            _activeClient->setTimeout(_timeoutMs);

            _state = STATE_CONNECTING;
            _stateStartTime = millis();
        }
    }

    void _handleConnecting() {
        if (!_activeClient) {
            _setError(ASYNC_HTTP_ERR_CONNECT);
            _finishRequest();
            return;
        }

        LOG_ASYNC_HTTP(printf_P, PSTR("[AsyncHTTP] Connecting to %s:%u (%s)...\n"),
                       _currentUrl.host.c_str(), _currentUrl.port, _currentUrl.isHttps ? "HTTPS" : "HTTP");

        bool ok = false;
#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32)
        if (_currentUrl.isHttps) {
            unsigned long hsSec = (_timeoutMs + 999UL) / 1000UL;
            if (hsSec < 1) hsSec = 1;
            _clientHttps.setHandshakeTimeout(hsSec);
            ok = _clientHttps.connect(_currentUrl.host.c_str(), _currentUrl.port, (int32_t)_timeoutMs);
        } else {
            ok = _clientHttp.connect(_currentUrl.host.c_str(), _currentUrl.port, (int32_t)_timeoutMs);
        }
#else
        _activeClient->setTimeout(_timeoutMs);
        ok = _activeClient->connect(_currentUrl.host.c_str(), _currentUrl.port);
#endif

        // Если за время блокирующего connect() вызвали stop() — сразу прерываемся
        if (!_started || _stopRequested) {
            _closeAllClients();
            return;
        }

        if (!ok) {
            LOG_ASYNC_HTTP(println, F("[AsyncHTTP] Connection failed!"));
            _setError(ASYNC_HTTP_ERR_CONNECT);
            _finishRequest();
            return;
        }

        LOG_ASYNC_HTTP(printf_P, PSTR("[AsyncHTTP] Connected! Free Heap: %lu\n"), (long unsigned int)ESP.getFreeHeap());
        _connectedHost = _currentUrl.host;
        _connectedPort = _currentUrl.port;
        _connectedIsHttps = _currentUrl.isHttps;

        _state = STATE_SENDING;
        _stateStartTime = millis();
    }

    bool _hasCustomHeader(const char* name) const {
        for (const auto& h : _currentReq.headers) {
            if (h.name.equalsIgnoreCase(name)) return true;
        }
        return false;
    }

    bool _writeAll(const uint8_t* data, size_t len) {
        size_t total = 0;
        while (total < len) {
            if (!_activeClient || !_activeClient->connected()) return false;
            size_t chunk = len - total;
            if (chunk > 512) chunk = 512;
            size_t n = _activeClient->write(data + total, chunk);
            if (n == 0) {
                return false;
            }
            total += n;
            yield();
        }
        return true;
    }

    void _retryFreshConnection() {
        LOG_ASYNC_HTTP(println, F("[AsyncHTTP] Stale Keep-Alive socket detected, reconnecting..."));
        _closeActiveClient();
        _reusedKeepAlive = false;
        _activeClient = _currentUrl.isHttps ? static_cast<Client*>(&_clientHttps)
                                            : static_cast<Client*>(&_clientHttp);
        _activeClient->setTimeout(_timeoutMs);
        _state = STATE_CONNECTING;
        _stateStartTime = millis();
    }

    void _handleSending() {
        if (!_activeClient) {
            _setError(ASYNC_HTTP_ERR_SEND);
            _finishRequest();
            return;
        }

        const char* methodStr = "GET";
        switch (_currentReq.method) {
            case ASYNC_HTTP_GET: methodStr = "GET"; break;
            case ASYNC_HTTP_POST: methodStr = "POST"; break;
            case ASYNC_HTTP_PUT: methodStr = "PUT"; break;
            case ASYNC_HTTP_DELETE: methodStr = "DELETE"; break;
            case ASYNC_HTTP_HEAD: methodStr = "HEAD"; break;
            case ASYNC_HTTP_PATCH: methodStr = "PATCH"; break;
        }

        // Формируем только блок заголовков (без копирования payload для экономии RAM)
        String hdr;
        hdr.reserve(256 + _currentReq.headers.size() * 48);
        hdr += methodStr;
        hdr += ' ';
        hdr += _currentUrl.path;
        hdr += F(" HTTP/1.1\r\n");

        if (!_hasCustomHeader("Host")) {
            hdr += F("Host: ");
            hdr += _currentUrl.host;
            if ((!_currentUrl.isHttps && _currentUrl.port != 80) ||
                (_currentUrl.isHttps && _currentUrl.port != 443)) {
                hdr += ':';
                hdr += String(_currentUrl.port);
            }
            hdr += F("\r\n");
        }

        if (!_hasCustomHeader("User-Agent")) {
            hdr += F("User-Agent: AsyncHTTP/1.0\r\n");
        }
        if (!_hasCustomHeader("Accept")) {
            hdr += F("Accept: */*\r\n");
        }
        if (!_hasCustomHeader("Connection")) {
            if (_keepAliveTimeoutSec > 0) {
                hdr += F("Connection: keep-alive\r\n");
            } else {
                hdr += F("Connection: close\r\n");
            }
        }

        if (_currentReq.payload.length() > 0 || _currentReq.method == ASYNC_HTTP_POST ||
            _currentReq.method == ASYNC_HTTP_PUT || _currentReq.method == ASYNC_HTTP_PATCH) {
            if (_currentReq.contentType.length() > 0 && !_hasCustomHeader("Content-Type")) {
                hdr += F("Content-Type: ");
                hdr += _currentReq.contentType;
                hdr += F("\r\n");
            }
            if (!_hasCustomHeader("Content-Length")) {
                hdr += F("Content-Length: ");
                hdr += String(_currentReq.payload.length());
                hdr += F("\r\n");
            }
        }

        for (const auto& h : _currentReq.headers) {
            hdr += h.name;
            hdr += F(": ");
            hdr += h.value;
            hdr += F("\r\n");
        }

        hdr += F("\r\n");

        LOG_ASYNC_HTTP(printf_P, PSTR("[AsyncHTTP] -> %s %s (body %u bytes)\n"),
                       methodStr, _currentUrl.path.c_str(), (unsigned)_currentReq.payload.length());

        bool sentOk = _writeAll((const uint8_t*)hdr.c_str(), hdr.length());
        if (sentOk && _currentReq.payload.length() > 0) {
            sentOk = _writeAll((const uint8_t*)_currentReq.payload.c_str(), _currentReq.payload.length());
        }

        if (!sentOk) {
            if (_reusedKeepAlive) {
                _retryFreshConnection();
                return;
            }
            LOG_ASYNC_HTTP(println, F("[AsyncHTTP] Send failed!"));
            _setError(ASYNC_HTTP_ERR_SEND);
            _finishRequest();
            return;
        }

        _resetHeaderParseState();
        _state = STATE_WAIT_HEADERS;
        _stateStartTime = millis();
    }

    void _handleWaitHeaders() {
        if (!_activeClient) {
            _setError(ASYNC_HTTP_ERR_CONNECT);
            _finishRequest();
            return;
        }

        if (_activeClient->available() > 0) {
            _state = STATE_READ_HEADERS;
            _stateStartTime = millis();
            return;
        }

        if (!_activeClient->connected()) {
            // Если сервер закрыл простаивающий Keep-Alive сокет прямо в момент отправки — делаем 1 переподключение
            if (_reusedKeepAlive) {
                _retryFreshConnection();
                return;
            }
            LOG_ASYNC_HTTP(println, F("[AsyncHTTP] Connection dropped waiting for response!"));
            _setError(ASYNC_HTTP_ERR_CONNECT);
            _finishRequest();
            return;
        }

        if (millis() - _stateStartTime > _timeoutMs) {
            LOG_ASYNC_HTTP(println, F("[AsyncHTTP] Response headers timeout!"));
            _setError(ASYNC_HTTP_ERR_TIMEOUT);
            _finishRequest();
            return;
        }
    }

    void _handleReadHeaders() {
        if (!_activeClient) {
            _setError(ASYNC_HTTP_ERR_READ_TIMEOUT);
            _finishRequest();
            return;
        }

        size_t bytesThisTick = 0;
        while (_activeClient->available() > 0 && bytesThisTick < MAX_BYTES_PER_TICK) {
            int b = _activeClient->read();
            if (b < 0) {
                break;
            }
            bytesThisTick++;
            _gotAnyHeaderByte = true;
            _reusedKeepAlive = false;

            char c = (char)b;
            if (c == '\n') {
                String line = _headerLine;
                line.trim();
                _headerLine = "";

                if (line.length() == 0) {
                    // Пустая строка означает конец блока HTTP-заголовков
                    _onHeadersFinished();
                    return;
                }

                if (!_gotStatusLine) {
                    if (line.startsWith(F("HTTP/1."))) {
                        _isHttp10 = line.startsWith(F("HTTP/1.0"));
                        int sp = line.indexOf(' ');
                        if (sp > 0 && sp + 4 <= (int)line.length()) {
                            _httpStatusCode = line.substring(sp + 1, sp + 4).toInt();
                            _response.code = _httpStatusCode;
                            _gotStatusLine = (_httpStatusCode >= 100 && _httpStatusCode <= 599);
                        }
                    }
                    if (!_gotStatusLine) {
                        LOG_ASYNC_HTTP(printf_P, PSTR("[AsyncHTTP] Invalid HTTP status line: %s\n"), line.c_str());
                        _setError(ASYNC_HTTP_ERR_PARSE);
                        _finishRequest();
                        return;
                    }
                } else {
                    int colon = line.indexOf(':');
                    if (colon > 0) {
                        String name = line.substring(0, colon);
                        String val = line.substring(colon + 1);
                        name.trim();
                        val.trim();

                        if (name.equalsIgnoreCase(F("Content-Length"))) {
                            char* endPtr = nullptr;
                            errno = 0;
                            long cl = strtol(val.c_str(), &endPtr, 10);
                            if (endPtr == val.c_str() || *endPtr != '\0' || errno == ERANGE || cl < 0) {
                                _setError(ASYNC_HTTP_ERR_PARSE);
                                _finishRequest();
                                return;
                            }
                            _contentLength = cl;
                            _response.contentLength = (cl > INT_MAX) ? INT_MAX : (int)cl;
                        } else if (name.equalsIgnoreCase(F("Transfer-Encoding"))) {
                            String lowerVal = val;
                            lowerVal.toLowerCase();
                            if (lowerVal.indexOf(F("chunked")) >= 0) {
                                _isChunked = true;
                            }
                        } else if (name.equalsIgnoreCase(F("Connection"))) {
                            String lowerVal = val;
                            lowerVal.toLowerCase();
                            if (lowerVal.indexOf(F("close")) >= 0) {
                                _connectionClose = true;
                            }
                            if (lowerVal.indexOf(F("keep-alive")) >= 0) {
                                _hasExplicitKeepAlive = true;
                            }
                        } else if (name.equalsIgnoreCase(F("Content-Type"))) {
                            _response.contentType = val;
                        } else if (name.equalsIgnoreCase(F("Location"))) {
                            _location = val;
                        }

                        if (_response.headers.size() < MAX_HEADER_COUNT) {
                            _response.headers.push_back({name, val});
                        }
                    }
                }
            } else if (c != '\r') {
                if (_headerLine.length() >= MAX_HEADER_LINE_LEN) {
                    LOG_ASYNC_HTTP(println, F("[AsyncHTTP] Header line too long!"));
                    _setError(ASYNC_HTTP_ERR_PARSE);
                    _finishRequest();
                    return;
                }
                _headerLine += c;
            }
        }

        if (!_activeClient->connected() && !_activeClient->available()) {
            if (_reusedKeepAlive && !_gotAnyHeaderByte) {
                _retryFreshConnection();
                return;
            }
            LOG_ASYNC_HTTP(println, F("[AsyncHTTP] Connection dropped reading headers!"));
            _setError(ASYNC_HTTP_ERR_READ_TIMEOUT);
            _finishRequest();
            return;
        }

        if (millis() - _stateStartTime > _timeoutMs) {
            LOG_ASYNC_HTTP(println, F("[AsyncHTTP] Read headers timeout!"));
            _setError(ASYNC_HTTP_ERR_READ_TIMEOUT);
            _finishRequest();
        }
    }

    String _resolveRedirectUrl(const String& loc) const {
        if (loc.startsWith(F("http://")) || loc.startsWith(F("https://"))) {
            return loc;
        }
        String scheme = _currentUrl.isHttps ? F("https://") : F("http://");
        if (loc.startsWith(F("//"))) {
            return (_currentUrl.isHttps ? String(F("https:")) : String(F("http:"))) + loc;
        }
        String origin = scheme + _currentUrl.host;
        if ((!_currentUrl.isHttps && _currentUrl.port != 80) ||
            (_currentUrl.isHttps && _currentUrl.port != 443)) {
            origin += ':';
            origin += String(_currentUrl.port);
        }
        if (loc.startsWith(F("/"))) {
            return origin + loc;
        }
        // Относительный путь без ведущего '/'
        String basePath = _currentUrl.path;
        int qIdx = basePath.indexOf('?');
        if (qIdx >= 0) basePath = basePath.substring(0, qIdx);
        int lastSlash = basePath.lastIndexOf('/');
        if (lastSlash >= 0) {
            basePath = basePath.substring(0, lastSlash + 1);
        } else {
            basePath = F("/");
        }
        return origin + basePath + loc;
    }

    void _onHeadersFinished() {
        // Промежуточные ответы 1xx (например, 100 Continue): сбрасываем заголовки и ждём основной ответ
        if (_gotStatusLine && _httpStatusCode >= 100 && _httpStatusCode < 200) {
            LOG_ASYNC_HTTP(printf_P, PSTR("[AsyncHTTP] <- Interim HTTP %d, continuing...\n"), _httpStatusCode);
            _resetHeaderParseState();
            _state = STATE_WAIT_HEADERS;
            _stateStartTime = millis();
            return;
        }

        if (!_gotStatusLine || _httpStatusCode <= 0) {
            _setError(ASYNC_HTTP_ERR_PARSE);
            _finishRequest();
            return;
        }

        // По RFC 9112 HTTP/1.0 закрывает соединение по умолчанию, если нет явного Connection: keep-alive
        if (_isHttp10 && !_hasExplicitKeepAlive) {
            _connectionClose = true;
        }

        LOG_ASYNC_HTTP(printf_P, PSTR("[AsyncHTTP] <- HTTP %d, Content-Length: %ld, Chunked: %d\n"),
                       _httpStatusCode, _contentLength, _isChunked ? 1 : 0);

        // Обработка автоматического перенаправления (301, 302, 303, 307, 308)
        if ((_httpStatusCode == 301 || _httpStatusCode == 302 || _httpStatusCode == 303 ||
             _httpStatusCode == 307 || _httpStatusCode == 308) && _location.length() > 0) {
            if (_followRedirects && _currentReq.redirectCount < _maxRedirects) {
                _currentReq.redirectCount++;
                _currentReq.url = _resolveRedirectUrl(_location);

                LOG_ASYNC_HTTP(printf_P, PSTR("[AsyncHTTP] Following redirect (%d) to: %s\n"),
                               _httpStatusCode, _currentReq.url.c_str());

                ParsedUrl newUrl = ParsedUrl::parse(_currentReq.url);
                if (!newUrl.valid) {
                    _setError(ASYNC_HTTP_ERR_INVALID_URL);
                    _finishRequest();
                    return;
                }

                // На 303 (и 301/302 для POST) переключаемся на GET без тела (RFC 9110)
                if (_httpStatusCode == 303 ||
                    ((_httpStatusCode == 301 || _httpStatusCode == 302) && _currentReq.method == ASYNC_HTTP_POST)) {
                    _currentReq.method = ASYNC_HTTP_GET;
                    _currentReq.payload = "";
                    _currentReq.contentType = "";
                }

                // При переходе на другой origin убираем чувствительные заголовки
                bool sameOrigin = (newUrl.host.equalsIgnoreCase(_currentUrl.host) &&
                                   newUrl.port == _currentUrl.port &&
                                   newUrl.isHttps == _currentUrl.isHttps);
                if (!sameOrigin && !_currentReq.headers.empty()) {
                    std::vector<AsyncHttpHeader> filtered;
                    filtered.reserve(_currentReq.headers.size());
                    for (const auto& h : _currentReq.headers) {
                        if (!h.name.equalsIgnoreCase(F("Authorization")) &&
                            !h.name.equalsIgnoreCase(F("Cookie"))) {
                            filtered.push_back(h);
                        }
                    }
                    _currentReq.headers = std::move(filtered);
                }

                // Всегда закрываем сокет при редиректе, чтобы не читать/не оставлять тело 301/302 в потоке
                _closeActiveClient();
                _reusedKeepAlive = false;

                _currentUrl = newUrl;
                _activeClient = _currentUrl.isHttps ? static_cast<Client*>(&_clientHttps)
                                                    : static_cast<Client*>(&_clientHttp);
                _activeClient->setTimeout(_timeoutMs);

                _state = STATE_CONNECTING;
                _stateStartTime = millis();
                return;
            } else if (_followRedirects && _currentReq.redirectCount >= _maxRedirects) {
                _setError(ASYNC_HTTP_ERR_TOO_MANY_REDIRECTS);
                _finishRequest();
                return;
            }
        }

        // RFC 9110 / RFC 9112: HEAD, 204 No Content и 304 Not Modified никогда не содержат тела
        if (_currentReq.method == ASYNC_HTTP_HEAD || _httpStatusCode == 204 || _httpStatusCode == 304) {
            _onBodyFinished();
            return;
        }

        if (_isChunked) {
            _chunkState = CHUNK_STATE_SIZE;
            _chunkRemaining = 0;
            _chunkLine = "";
            _state = STATE_READ_BODY;
            _stateStartTime = millis();
        } else if (_contentLength == 0) {
            _onBodyFinished();
        } else if (_contentLength > 0) {
            if ((size_t)_contentLength > _maxBodySize) {
                LOG_ASYNC_HTTP(printf_P, PSTR("[AsyncHTTP] Content-Length (%ld) exceeds maxBodySize (%u)\n"),
                               _contentLength, (unsigned)_maxBodySize);
                _setError(ASYNC_HTTP_ERR_TOO_LARGE);
                _finishRequest();
                return;
            }
            _response.body.reserve((size_t)_contentLength + 1);
            _state = STATE_READ_BODY;
            _stateStartTime = millis();
        } else {
            _state = STATE_READ_BODY;
            _stateStartTime = millis();
        }
    }

    void _handleReadBodyChunked() {
        if (!_activeClient) {
            _setError(ASYNC_HTTP_ERR_READ_TIMEOUT);
            _finishRequest();
            return;
        }

        size_t bytesThisTick = 0;
        while (_activeClient->available() > 0 && bytesThisTick < MAX_BYTES_PER_TICK) {
            switch (_chunkState) {
                case CHUNK_STATE_SIZE: {
                    int b = _activeClient->read();
                    if (b < 0) {
                        bytesThisTick = MAX_BYTES_PER_TICK;
                        break;
                    }
                    bytesThisTick++;
                    _stateStartTime = millis();
                    char c = (char)b;

                    if (c == '\n') {
                        String line = _chunkLine;
                        line.trim();
                        _chunkLine = "";

                        if (line.length() == 0) {
                            break;
                        }

                        int sc = line.indexOf(';');
                        if (sc >= 0) {
                            line = line.substring(0, sc);
                            line.trim();
                        }

                        // Строгая проверка hex-длины чанка
                        bool validHex = (line.length() > 0);
                        for (size_t i = 0; i < line.length(); i++) {
                            if (!isxdigit((unsigned char)line[i])) {
                                validHex = false;
                                break;
                            }
                        }

                        if (!validHex) {
                            LOG_ASYNC_HTTP(printf_P, PSTR("[AsyncHTTP] Bad chunk size hex: '%s'\n"), line.c_str());
                            _setError(ASYNC_HTTP_ERR_PARSE);
                            _finishRequest();
                            return;
                        }

                        errno = 0;
                        unsigned long sz = strtoul(line.c_str(), nullptr, 16);
                        if (errno == ERANGE) {
                            _setError(ASYNC_HTTP_ERR_TOO_LARGE);
                            _finishRequest();
                            return;
                        }

                        if (sz == 0) {
                            _chunkState = CHUNK_STATE_TRAILERS;
                        } else {
                            if (sz > _maxBodySize || _response.body.length() + sz > _maxBodySize) {
                                _setError(ASYNC_HTTP_ERR_TOO_LARGE);
                                _finishRequest();
                                return;
                            }
                            _chunkRemaining = (size_t)sz;
                            _chunkState = CHUNK_STATE_DATA;
                        }
                    } else if (c != '\r') {
                        if (_chunkLine.length() >= MAX_CHUNK_LINE_LEN) {
                            _setError(ASYNC_HTTP_ERR_PARSE);
                            _finishRequest();
                            return;
                        }
                        _chunkLine += c;
                    }
                    break;
                }

                case CHUNK_STATE_DATA: {
                    size_t avail = _activeClient->available();
                    size_t toRead = (avail < _chunkRemaining) ? avail : _chunkRemaining;
                    size_t budget = MAX_BYTES_PER_TICK - bytesThisTick;
                    if (toRead > budget) toRead = budget;
                    if (toRead > 128) toRead = 128;

                    char buf[128];
                    int n = _activeClient->read((uint8_t*)buf, toRead);
                    if (n <= 0) {
                        bytesThisTick = MAX_BYTES_PER_TICK;
                        break;
                    }
                    bytesThisTick += (size_t)n;
                    _stateStartTime = millis();
                    _chunkRemaining -= (size_t)n;

                    if (_response.body.length() + (size_t)n <= _maxBodySize) {
                        if (!_response.body.concat(buf, (unsigned int)n)) {
                            // OOM при расширении строки
                            _setError(ASYNC_HTTP_ERR_TOO_LARGE);
                            _finishRequest();
                            return;
                        }
                    } else {
                        _setError(ASYNC_HTTP_ERR_TOO_LARGE);
                        _finishRequest();
                        return;
                    }

                    if (_chunkRemaining == 0) {
                        _chunkState = CHUNK_STATE_CRLF;
                    }
                    break;
                }

                case CHUNK_STATE_CRLF: {
                    int b = _activeClient->read();
                    if (b < 0) {
                        bytesThisTick = MAX_BYTES_PER_TICK;
                        break;
                    }
                    bytesThisTick++;
                    _stateStartTime = millis();
                    char c = (char)b;
                    if (c == '\n') {
                        _chunkState = CHUNK_STATE_SIZE;
                    } else if (c != '\r') {
                        _setError(ASYNC_HTTP_ERR_PARSE);
                        _finishRequest();
                        return;
                    }
                    break;
                }

                case CHUNK_STATE_TRAILERS: {
                    int b = _activeClient->read();
                    if (b < 0) {
                        bytesThisTick = MAX_BYTES_PER_TICK;
                        break;
                    }
                    bytesThisTick++;
                    _stateStartTime = millis();
                    char c = (char)b;
                    if (c == '\n') {
                        String line = _chunkLine;
                        line.trim();
                        _chunkLine = "";
                        if (line.length() == 0) {
                            _onBodyFinished();
                            return;
                        }
                    } else if (c != '\r') {
                        if (_chunkLine.length() >= MAX_HEADER_LINE_LEN) {
                            _setError(ASYNC_HTTP_ERR_PARSE);
                            _finishRequest();
                            return;
                        }
                        _chunkLine += c;
                    }
                    break;
                }
            }
        }

        if (!_activeClient->connected() && !_activeClient->available()) {
            if (_chunkState == CHUNK_STATE_TRAILERS) {
                _onBodyFinished();
            } else {
                _setError(ASYNC_HTTP_ERR_READ_TIMEOUT);
                _finishRequest();
            }
            return;
        }

        if (millis() - _stateStartTime > _timeoutMs) {
            LOG_ASYNC_HTTP(println, F("[AsyncHTTP] Chunked body read timeout!"));
            _setError(ASYNC_HTTP_ERR_READ_TIMEOUT);
            _finishRequest();
        }
    }

    void _handleReadBodyContentLength() {
        if (!_activeClient) {
            _setError(ASYNC_HTTP_ERR_READ_TIMEOUT);
            _finishRequest();
            return;
        }

        size_t bytesThisTick = 0;
        while (_activeClient->available() > 0 &&
               (long)_response.body.length() < _contentLength &&
               bytesThisTick < MAX_BYTES_PER_TICK) {
            size_t avail = _activeClient->available();
            size_t needed = (size_t)(_contentLength - (long)_response.body.length());
            size_t toRead = (avail < needed) ? avail : needed;
            size_t budget = MAX_BYTES_PER_TICK - bytesThisTick;
            if (toRead > budget) toRead = budget;
            if (toRead > 128) toRead = 128;

            char buf[128];
            int n = _activeClient->read((uint8_t*)buf, toRead);
            if (n <= 0) {
                break;
            }
            bytesThisTick += (size_t)n;
            _stateStartTime = millis();

            if (_response.body.length() + (size_t)n <= _maxBodySize) {
                if (!_response.body.concat(buf, (unsigned int)n)) {
                    _setError(ASYNC_HTTP_ERR_TOO_LARGE);
                    _finishRequest();
                    return;
                }
            } else {
                _setError(ASYNC_HTTP_ERR_TOO_LARGE);
                _finishRequest();
                return;
            }
        }

        if ((long)_response.body.length() >= _contentLength) {
            _onBodyFinished();
            return;
        }

        if (!_activeClient->connected() && !_activeClient->available()) {
            _setError(ASYNC_HTTP_ERR_READ_TIMEOUT);
            _finishRequest();
            return;
        }

        if (millis() - _stateStartTime > _timeoutMs) {
            LOG_ASYNC_HTTP(println, F("[AsyncHTTP] Body read timeout!"));
            _setError(ASYNC_HTTP_ERR_READ_TIMEOUT);
            _finishRequest();
        }
    }

    void _handleReadBodyEof() {
        if (!_activeClient) {
            _setError(ASYNC_HTTP_ERR_READ_TIMEOUT);
            _finishRequest();
            return;
        }

        size_t bytesThisTick = 0;
        while (_activeClient->available() > 0 && bytesThisTick < MAX_BYTES_PER_TICK) {
            size_t toRead = _activeClient->available();
            size_t budget = MAX_BYTES_PER_TICK - bytesThisTick;
            if (toRead > budget) toRead = budget;
            if (toRead > 128) toRead = 128;

            char buf[128];
            int n = _activeClient->read((uint8_t*)buf, toRead);
            if (n <= 0) {
                break;
            }
            bytesThisTick += (size_t)n;
            _stateStartTime = millis();

            if (_response.body.length() + (size_t)n <= _maxBodySize) {
                if (!_response.body.concat(buf, (unsigned int)n)) {
                    _setError(ASYNC_HTTP_ERR_TOO_LARGE);
                    _finishRequest();
                    return;
                }
            } else {
                _setError(ASYNC_HTTP_ERR_TOO_LARGE);
                _finishRequest();
                return;
            }
        }

        if (!_activeClient->connected() && !_activeClient->available()) {
            _onBodyFinished();
            return;
        }

        if (millis() - _stateStartTime > _timeoutMs) {
            LOG_ASYNC_HTTP(println, F("[AsyncHTTP] Body read timeout (EOF)!"));
            _setError(ASYNC_HTTP_ERR_READ_TIMEOUT);
            _finishRequest();
        }
    }

    void _onBodyFinished() {
        LOG_ASYNC_HTTP(printf_P, PSTR("[AsyncHTTP] Finished: HTTP %d, body length: %u bytes\n"),
                       _response.code, (unsigned)_response.body.length());

        if (_connectionClose || _keepAliveTimeoutSec == 0 || _closeRequested) {
            _closeActiveClient();
            _closeRequested = false;
        } else {
            _idleStartTime = millis();
        }

        _finishRequest();
    }

    void _finishRequest() {
        if (_lastError != ASYNC_HTTP_OK && _response.code >= 0) {
            _response.code = _lastError;
        }

        if (_lastError != ASYNC_HTTP_OK || _connectionClose ||
            _keepAliveTimeoutSec == 0 || _closeRequested || !_started) {
            _closeActiveClient();
            _closeRequested = false;
        }

        // Забираем ответ и колбэк в локальные переменные и ПОЛНОСТЬЮ сбрасываем FSM ДО вызова колбэка
        // (исключает реентерабельность и освобождает буферы класса немедленно).
        // _lastError намеренно НЕ сбрасывается здесь, чтобы getLastError() работал после завершения запроса.
        AsyncHttpResponse finishedResp = std::move(_response);
        AsyncHttpCallback cb = std::move(_currentReq.callback);

        _resetActiveRequestBuffers();
        _state = STATE_IDLE;

        if (cb) {
            _inCallback = true;
            cb(finishedResp);
            _inCallback = false;
        }

        // Следующий запрос из очереди подхватится на следующем вызове tick() с чистым стеком (без рекурсии).
    }
};

#endif // ASYNC_HTTP_H
