#include <cstdlib>
#include <iostream>
#include <pthread.h>
#include <string>
#include <unistd.h>

// Несериализуемое событие, передаваемое строго по указателю
class Event {
public:
    int id;
    std::string payload;

    Event(int eventId, const std::string& text)
        : id(eventId), payload(text) {}

    Event(const Event&) = delete;
    Event& operator=(const Event&) = delete;
};

class Monitor {
private:
    pthread_mutex_t mutex;
    pthread_cond_t cond;      // Уведомление потребителя о новом событии
    pthread_cond_t spaceFree; // Уведомление поставщика об освобождении буфера
    bool ready;
    bool stopping;
    Event* data;

public:
    Monitor() : ready(false), stopping(false), data(nullptr) {
        pthread_mutex_init(&mutex, nullptr);
        pthread_cond_init(&cond, nullptr);
        pthread_cond_init(&spaceFree, nullptr);
    }

    ~Monitor() {
        delete data;
        pthread_cond_destroy(&spaceFree);
        pthread_cond_destroy(&cond);
        pthread_mutex_destroy(&mutex);
    }

    Monitor(const Monitor&) = delete;
    Monitor& operator=(const Monitor&) = delete;

    // Вызывается потоком-поставщиком
    bool provide(Event* event) {
        if (event == nullptr) {
            return false;
        }

        pthread_mutex_lock(&mutex);

        // Ждём без активного опроса, пока потребитель не заберёт прошлое событие
        while (ready && !stopping) {
            pthread_cond_wait(&spaceFree, &mutex);
        }

        if (stopping) {
            pthread_mutex_unlock(&mutex);
            return false;
        }

        data = event;
        ready = true;

        std::cout << "[Поставщик]   Отправлено событие #" << event->id
                  << " (\"" << event->payload << "\", ptr=" << event << ")"
                  << std::endl;

        pthread_cond_signal(&cond);
        pthread_mutex_unlock(&mutex);
        return true;
    }

    // Вызывается потоком-потребителем
    Event* consume() {
        pthread_mutex_lock(&mutex);

        // Защита от ложных пробуждений (spurious wakeups)
        while (!ready && !stopping) {
            pthread_cond_wait(&cond, &mutex);
        }

        if (!ready && stopping) {
            pthread_mutex_unlock(&mutex);
            return nullptr;
        }

        Event* event = data;
        data = nullptr;
        ready = false;

        std::cout << "[Потребитель] Получено событие   #" << event->id
                  << " (\"" << event->payload << "\", ptr=" << event << ")"
                  << std::endl;

        pthread_cond_signal(&spaceFree);
        pthread_mutex_unlock(&mutex);
        return event;
    }

    // Корректное завершение монитора
    void stop() {
        pthread_mutex_lock(&mutex);
        stopping = true;
        pthread_cond_broadcast(&cond);
        pthread_cond_broadcast(&spaceFree);
        pthread_mutex_unlock(&mutex);
    }
};

struct ProducerArgs {
    Monitor* monitor;
    int totalEvents;
};

void* producerThread(void* arg) {
    ProducerArgs* args = static_cast<ProducerArgs*>(arg);

    for (int i = 1; i <= args->totalEvents; ++i) {
        sleep(1); // Задержка в 1 секунду

        Event* event = new Event(i, "Payload_" + std::to_string(i));

        if (!args->monitor->provide(event)) {
            delete event;
            break;
        }
    }

    args->monitor->stop();
    return nullptr;
}

void* consumerThread(void* arg) {
    Monitor* monitor = static_cast<Monitor*>(arg);

    while (Event* event = monitor->consume()) {
        // Обработка события и освобождение памяти
        delete event;
    }

    return nullptr;
}

int main(int argc, char* argv[]) {
    int totalEvents = 10;
    if (argc == 2) {
        int parsed = std::atoi(argv[1]);
        if (parsed > 0) {
            totalEvents = parsed;
        }
    }

    Monitor monitor;
    ProducerArgs prodArgs{&monitor, totalEvents};

    pthread_t consumer;
    pthread_t producer;

    if (pthread_create(&consumer, nullptr, consumerThread, &monitor) != 0) {
        std::cerr << "Ошибка создания потока-потребителя\n";
        return 1;
    }

    if (pthread_create(&producer, nullptr, producerThread, &prodArgs) != 0) {
        std::cerr << "Ошибка создания потока-поставщика\n";
        monitor.stop();
        pthread_join(consumer, nullptr);
        return 1;
    }

    pthread_join(producer, nullptr);
    pthread_join(consumer, nullptr);

    return 0;
}
