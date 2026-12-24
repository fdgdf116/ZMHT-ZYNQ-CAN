/*
 * thread.h
 *
 *  Created on: Dec 18, 2018
 *      Author: zynq
 */

#ifndef UTILITY_THREAD_H_
#define UTILITY_THREAD_H_

#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
#include <semaphore.h>
#include <atomic>
#include <string.h>
#include "worker_schedule.h"

class Mutex {
public:
	Mutex(bool init = false);
	~Mutex();

	bool Init();
	void Destroy();
	bool TryLock();
	bool Lock();
	bool Unlock();

private:
	bool initialized_;
	pthread_mutex_t	mutex_;
};
inline bool Mutex::Init() {
	if (!initialized_) {
		initialized_ = (pthread_mutex_init(&mutex_, NULL) == 0);
	}
	return initialized_;
}
inline void Mutex::Destroy() {
	if (initialized_) {
		pthread_mutex_destroy(&mutex_);
		initialized_ = false;
	}
}
inline bool Mutex::TryLock() {
	return pthread_mutex_trylock(&mutex_) == 0;
}
inline bool Mutex::Lock() {
	return pthread_mutex_lock(&mutex_) == 0;
}
inline bool Mutex::Unlock() {
	return pthread_mutex_unlock(&mutex_) == 0;
}

class MutexScopedLocker {
public:
	MutexScopedLocker(Mutex &mutex, bool initialLock = true) : mutex_(mutex), locked_(false) {
		if (initialLock) {
			Lock();
		}
	}

	~MutexScopedLocker() {
		Unlock();
	}

	void Lock() {
		if (!locked_) {
			mutex_.Lock();
			locked_ = true;
		}
	}

	void Unlock() {
		if (locked_) {
			mutex_.Unlock();
			locked_ = false;
		}
	}

private:
	Mutex	&mutex_;
	bool	locked_;
};
class ThreadCond
{
public:
	ThreadCond(bool init = false);
	~ThreadCond();
	int Init();
	int WaitCond(int second);  // return : 0 get cond;   <0  time out
	int WaitCond();
	void PostCond();

private:
	sem_t sem_;
	bool initial_;
	bool flag_;

};



class Thread;

class Runnable {
public:
	Runnable();
	virtual ~Runnable();
	virtual void Run(Thread *thread) = 0;
};

class Thread {
public:
	enum {
		PRIORITY_REALTIME = 49,
		PRIORITY_HIGH = 30,
		PRIORITY_NORMAL = 10,
		PRIORITY_LOW = 1,
	};

	Thread();
	virtual ~Thread();

	static void Sleep(int milliseconds);

	void Interrupt();
	void Kill();
	void Join();

	bool IsInterrupted() const;

	template <typename T>
	bool Run(void (T::*method)(Thread *thread), T *instance, int priority = Thread::PRIORITY_NORMAL);

	bool IsAlive() const;

private:
	std::atomic<bool> interrupted_;
	std::atomic<bool> alive_;
	pthread_t thread_;
	Runnable *runnable_;

	void Run();

	static void *ThreadProc(void *arg);
};
inline void Thread::Sleep(int milliseconds) {
	usleep(milliseconds * 1000);
}
inline void Thread::Interrupt() {
	interrupted_ = true;
}
inline bool Thread::IsInterrupted() const {
	return interrupted_;
}
inline bool Thread::IsAlive() const {
	return alive_;
}

template <typename T>
class RunnableMethod : public Runnable {
public:
	RunnableMethod(void (T::*method)(Thread *), T *instance);

	void Run(Thread *thread);

private:
	void (T::*method_)(Thread *);
	T *instance_;
};
template <typename T>
RunnableMethod<T>::RunnableMethod(void (T::*method)(Thread *), T *instance)
	: method_(method)
	, instance_(instance) {
}

template <typename T>
void RunnableMethod<T>::Run(Thread *thread) {
	(instance_->*method_)(thread);
}

template <typename T>
bool Thread::Run(void (T::*method)(Thread *thread), T *instance, int priority/* = Thread::PRIORITY_NORMAL*/) {
	if (alive_) {
		return false;
	}

	if (runnable_ != NULL) {
		delete runnable_;
	}

	runnable_ = new RunnableMethod<T>(method, instance);
	alive_ = true;
	interrupted_ = false;
	pthread_attr_t attr;
	(void)priority; // Retained for existing callers; SCHED_OTHER uses priority zero.
	int result = rs422_worker_attributes_init(&attr);
	if (result != 0) {
		fprintf(stderr, "422 thread attributes failed: %s\n", strerror(result));
		alive_ = false;
		return false;
	}
	result = pthread_create(&thread_, &attr, ThreadProc, this);
	if (result != 0) {
		fprintf(stderr, "422 pthread_create failed: %s\n", strerror(result));
		alive_ = false;
		pthread_attr_destroy(&attr);
		return false;
	}
	pthread_attr_destroy(&attr);

	int policy;
	sched_param param = {};
	if (pthread_getschedparam(thread_, &policy, &param) != 0) {
		printf("pthread_getschedparam failed\n");
	} else {
		printf("new thread:%lu;policy:%d;priority:%d\n", thread_, policy, param.sched_priority);
	}

	return alive_;
}



#endif /* UTILITY_THREAD_H_ */
