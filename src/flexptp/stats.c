#include "stats.h"

#include <memory.h>
#include <math.h>

#include "event.h"
#include "ptp_core.h"
#include "ptp_defs.h"
#include "settings_interface.h"


///\cond 0
#define S (gPtpCoreState)
///\endcond

// clear statistics
void ptp_clear_stats() {
	memset(&S.stats, 0, sizeof(PtpStats));
	S.stats.filtTimeErr = 100 * PTP_ACCURACY_LIMIT_NS; // prevent strange LOCKED-UNLOCKED-LOCKED series when starting up
	S.stats.filtAbsTimeErr = S.stats.filtTimeErr;
}

// reset the lock state
void ptp_reset_lock() {
	S.stats.filtTimeErr = 100 * PTP_ACCURACY_LIMIT_NS; // measure the next master from scratch, as after ptp_clear_stats()
	S.stats.filtAbsTimeErr = S.stats.filtTimeErr;

	// end a held lock with a single DIVERGED message and UNLOCKED event
	if (S.stats.locked) {
		CLILOG(S.logging.logid && S.logging.locked, "[LOG-LCKD] ");
		CLILOG(S.logging.locked, "PTP DIVERGED!\n");
		PTP_IUEV(PTP_UEV_UNLOCKED);
		S.stats.locked = false;
	}
}

// get statistics
const PtpStats* ptp_get_stats() {
	return &S.stats;
}
// filter parameters for statistics calculation
// WARNING: Data calculation won't be totally accurate due to unvertain sampling time!

#define PTP_TE_FILT_Fc_HZ (0.1) ///< Cutoff frequency (Hz)

// collect statistics
void ptp_collect_stats(int64_t d) {
	double a = exp(-PTP_TE_FILT_Fc_HZ * 2 * M_PI * (S.slave.messaging.syncPeriodMs / 1000.0));

	// performing time error filtering
	double y_prev = S.stats.filtTimeErr, y;
	y = a * y_prev + (1 - a) * d; // filtering equation
	S.stats.filtTimeErr = y;

	// Filter the magnitude for the lock decision: while the error swings between
	// signs (servo overshoot), the signed average passes through zero and would
	// report a brief LOCKED at every crossing.
	S.stats.filtAbsTimeErr = a * S.stats.filtAbsTimeErr + (1 - a) * fabs((double)d);

	// set locked state
	bool locked = ((S.stats.filtAbsTimeErr < (PTP_ACCURACY_LIMIT_NS)) && (ptp_get_current_master_clock_identity() != 0));

	// print "[LOG-LCKD]" only once
	bool lockStateChanged = (locked != S.stats.locked);
	CLILOG(S.logging.logid && S.logging.locked && lockStateChanged, "[LOG-LCKD] ");
	CLILOG(S.logging.locked && lockStateChanged, "PTP %s!\n", locked ? "LOCKED" : "DIVERGED");
	
	// invoke LOCKED/UNLOCKED event
	if (locked != S.stats.locked) {
		PTP_IUEV(locked ? PTP_UEV_LOCKED : PTP_UEV_UNLOCKED);
	}

	S.stats.locked = locked;
}
