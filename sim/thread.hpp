// std::thread, with enough stack on Apple systems: threads get only 512 KB there, and the search was made for 1 MB.

#pragma once

#include <thread>

#ifdef __APPLE__
#include <pthread.h>

#include <exception>
#include <memory>
#include <system_error>
#include <type_traits>
#include <utility>
#endif

namespace ap::sim {

#ifdef __APPLE__
    class Thread {
    public:
        Thread() = default;

        template <class F>
            requires(!std::is_same_v<std::remove_cvref_t<F>, Thread>)
        explicit Thread(F&& function) {
            using Body = std::decay_t<F>;
            auto body = std::make_unique<Body>(std::forward<F>(function));
            pthread_attr_t attributes;
            pthread_attr_init(&attributes);
            pthread_attr_setstacksize(&attributes, size_t{2} << 20);
            int const error = pthread_create(&m_thread, &attributes, [](void* argument) -> void* {
                std::unique_ptr<Body> const run(static_cast<Body*>(argument));
                (*run)();
                return nullptr;
            }, body.get());
            pthread_attr_destroy(&attributes);
            if (error != 0) throw std::system_error(error, std::generic_category());
            (void)body.release();
            m_joinable = true;
        }

        Thread(Thread&& other) noexcept : m_thread(other.m_thread), m_joinable(std::exchange(other.m_joinable, false)) {}
        Thread& operator=(Thread&& other) noexcept {
            if (m_joinable) std::terminate();
            m_thread = other.m_thread;
            m_joinable = std::exchange(other.m_joinable, false);
            return *this;
        }
        ~Thread() {
            if (m_joinable) std::terminate();
        }

        bool joinable() const { return m_joinable; }
        void join() {
            pthread_join(m_thread, nullptr);
            m_joinable = false;
        }
        void detach() {
            pthread_detach(m_thread);
            m_joinable = false;
        }

    private:
        pthread_t m_thread{};
        bool m_joinable = false;
    };
#else
    using Thread = std::thread;
#endif

}
