/*
 * A race-free WaitSemaEx() (ps2sdk v2.0.0), linked in with -Wl,--wrap=WaitSemaEx
 *
 * The SDK's version arms a timer alarm that releases the waiting thread, waits
 * on the semaphore, then releases the alarm by its ID. It's used for every
 * timed wait: lwIP (libps2ip's sys_arch, which also runs the TCP/IP timers),
 * SDL semaphores and pthreads. Two races there make threads hang:
 *
 * - The alarm can fire before the thread reaches WaitSema(), when a higher
 *   priority thread (the loading screen draws at 32, above the main thread)
 *   preempts it for longer than the timeout. The release then does nothing, and
 *   WaitSema() waits with no timeout at all.
 *
 * - When the alarm fired, its slot is freed and goes to the next alarm set, by
 *   any thread. The ID check only keeps 7 bits of a reuse count, so the later
 *   ReleaseTimerAlarm() with the stale ID cancels that other thread's alarm,
 *   one time in 128: a nanosleep() or another timed wait then never returns.
 *
 * Here the alarm only releases the thread once it's waiting on the semaphore
 * (it's re-armed for a moment later until then), and the waiter only releases
 * the alarm if it hasn't fired, both checked with interrupts off.
 */
#include <kernel.h>
#include <timer.h>
#include <timer_alarm.h>

enum { TW_WAITING, TW_DONE, TW_FIRED };

typedef struct
{
	s32 thread_id;
	s32 sema_id;
	volatile int state;
} timed_wait_t;

// bus clocks before trying again, when the thread isn't waiting yet (the timer's minimum, ~100 us)
#define TW_RETRY_CLOCKS     0x4000

static u64 timed_wait_alarm(s32 alarm_id, u64 scheduled_time, u64 actual_time, void *arg, void *pc_value)
{
	timed_wait_t *tw = arg;
	ee_thread_status_t th;

	(void) alarm_id;
	(void) scheduled_time;
	(void) actual_time;
	(void) pc_value;

	// the waiter got the semaphore and released the alarm: can't happen here (interrupts off), but be safe
	if (tw->state != TW_WAITING)
		return 0;

	// not waiting on the semaphore yet (preempted after setting the alarm): try again shortly
	if (iReferThreadStatus(tw->thread_id, &th) < 0 || !(th.status & THS_WAIT) || th.waitType != 2 || th.waitId != (u32) tw->sema_id)
		return TW_RETRY_CLOCKS;

	tw->state = TW_FIRED;
	iReleaseWaitThread(tw->thread_id);
	return 0;
}

s32 __wrap_WaitSemaEx(s32 semaid, int signal, u64 *timeout)
{
	timed_wait_t tw;
	s32 alarm_id, ret;
	u32 intr;

	// as the SDK's: other values aren't implemented
	if (signal != 1)
		return -100;

	if (timeout == NULL)
		return WaitSema(semaid);

	if (*timeout == 0)
	{
		ret = PollSema(semaid);
		return (ret < 0) ? ret : semaid;
	}

	tw.thread_id = GetThreadId();
	tw.sema_id = semaid;
	tw.state = TW_WAITING;

	alarm_id = SetTimerAlarm(USec2TimerBusClock(*timeout), &timed_wait_alarm, &tw);

	// no alarm left: poll rather than wait for ever
	if (alarm_id < 0)
	{
		ret = PollSema(semaid);
		return (ret < 0) ? ret : semaid;
	}

	ret = WaitSema(semaid);

	// with interrupts off the alarm either fired (its slot may be another
	// alarm's already: don't touch it) or is still pending and can't fire now
	intr = DIntr();
	if (tw.state != TW_FIRED)
	{
		tw.state = TW_DONE;
		iReleaseTimerAlarm(alarm_id);
	}
	if (intr)
		EIntr();

	return ret;
}
