"""Patient progress for the staff site, worked out from what patients logged at the station.

A "session" is a day on which the patient logged anything at the station.

Flags follow CCCARE's rules from the "Dosages & Exercise Sessions" doc:
- Increase load: "Once they can complete 20 reps with proper form for two sessions in a row,
  their loads are increased." Shown for a strength exercise when, in each of the last 2 sessions
  it was done, every prescribed set reached 20+ reps at the current load. It clears by itself
  once staff raise the load, because the older logs at the lower load no longer count.
- New exercises due: "a set of new exercises is introduced after every 12 sessions."
  Shown for a strength exercise that has been in the plan for 12+ sessions.
"""
from collections import defaultdict
from dataclasses import dataclass
from datetime import date, datetime, time

REPS_TO_PROGRESS = 20
SESSIONS_IN_A_ROW = 2
SESSIONS_PER_ROTATION = 12


@dataclass
class Flag:
    kind: str      # "increase_load" or "new_exercises"
    exercise: str
    message: str


def _logs_by_day(logs):
    days = defaultdict(list)
    for log in logs:
        days[log.logged_at.date()].append(log)
    return days


def _at_current_load(logged_load, current_load):
    if current_load is None:  # bodyweight exercise: any load counts
        return True
    return logged_load is not None and logged_load >= current_load


def _hit_target(day_logs, dosage):
    """Every prescribed set done with 20+ reps at the current load."""
    good_sets = {
        log.set_number for log in day_logs
        if (log.reps or 0) >= REPS_TO_PROGRESS and _at_current_load(log.load_lb, dosage.load_lb)
    }
    return len(good_sets) >= (dosage.sets or 1)


def patient_flags(patient):
    """All flags for one patient, in plan order."""
    session_days = set(_logs_by_day(patient.logs))
    plan = sorted(
        (d for d in patient.dosages if d.is_active and d.exercise_type == "strength"),
        key=lambda d: (d.position, d.dosage_id),
    )

    flags = []
    for dosage in plan:
        days = _logs_by_day(dosage.logs)
        recent = sorted(days)[-SESSIONS_IN_A_ROW:]
        if len(recent) == SESSIONS_IN_A_ROW and all(_hit_target(days[day], dosage) for day in recent):
            if dosage.load_lb is None:
                advice = "Consider adding load or a harder variation."
            else:
                advice = f"Consider raising the load from {dosage.load_lb:g} lb."
            flags.append(Flag(
                "increase_load", dosage.exercise,
                f"{REPS_TO_PROGRESS}+ reps on every set for {SESSIONS_IN_A_ROW} sessions in a row. {advice}",
            ))

        sessions_in_plan = sum(1 for day in session_days if dosage.created_on is None or day >= dosage.created_on)
        if sessions_in_plan >= SESSIONS_PER_ROTATION:
            flags.append(Flag(
                "new_exercises", dosage.exercise,
                f"In the plan for {sessions_in_plan} sessions. Time to swap in a new exercise.",
            ))
    return flags


@dataclass
class SessionDay:
    day: date
    scheduled: bool
    done: int = 0         # prescribed sets (or cardio/mobility items) logged
    prescribed: int = 0

    @property
    def attended(self):
        return self.done > 0

    @property
    def percent(self):
        """% of the plan logged, or None for a scheduled day with nothing logged."""
        if not self.attended:
            return None
        return round(100 * self.done / self.prescribed) if self.prescribed else 100


def _units(dosage):
    """How many things the patient logs for this exercise: one per set, or 1 for cardio/mobility."""
    return (dosage.sets or 1) if dosage.exercise_type == "strength" else 1


def session_completion(patient, max_sessions=12, today=None):
    """Attendance and plan completion for the last `max_sessions` days, oldest first.

    Days shown = days anything was logged + scheduled days before today (today isn't "missed" yet).
    The plan isn't versioned, so past days are compared against the current sets count.
    An exercise counts on a day if it was active and already in the plan, or if it was logged
    that day (so a removed exercise only counts on the days it was actually done).
    """
    today = today or date.today()
    logged = _logs_by_day(patient.logs)
    scheduled = {s.date for s in patient.sessions if s.date and s.is_scheduled}
    past_scheduled = {d for d in scheduled if d < today}
    days = sorted(set(logged) | past_scheduled)[-max_sessions:]

    rows = []
    for day in days:
        row = SessionDay(day, scheduled=day in scheduled)
        sets_by_dosage = defaultdict(set)
        for log in logged.get(day, []):
            sets_by_dosage[log.dosage_id].add(log.set_number)
        for dosage in patient.dosages:
            in_plan = dosage.is_active and (dosage.created_on is None or dosage.created_on <= day)
            if not in_plan and dosage.dosage_id not in sets_by_dosage:
                continue
            units = _units(dosage)
            row.prescribed += units
            row.done += min(len(sets_by_dosage.get(dosage.dosage_id, ())), units)
        rows.append(row)
    return rows


def _round_starts(day_logs, dosages):
    """When each round of the plan done on one day started, earliest first.

    A round is one pass through the whole plan (see _due_today in api.py). Set numbers keep
    counting up through the day, so set 3 of a 2-set exercise belongs to the 2nd round."""
    starts = {}
    for log in day_logs:
        dosage = dosages.get(log.dosage_id)
        per_round = _units(dosage) if dosage else 1
        round_no = (max(log.set_number or 1, 1) - 1) // per_round + 1
        if round_no not in starts or log.logged_at < starts[round_no]:
            starts[round_no] = log.logged_at
    return sorted(starts.values())


def session_status(patient, today=None):
    """{session_id: "attended" | "missed" | "today" | "upcoming"} for every scheduled session.

    Each round of the plan done at the station attends one session that day. A session added on
    its own day only counts rounds started after it was added, so it shows "today" until the
    patient does a round, not "attended" because of something they did earlier. A session added
    ahead of time, or afterwards to record a past day, counts anything done that day."""
    today = today or date.today()
    dosages = {d.dosage_id: d for d in patient.dosages}
    rounds = {day: _round_starts(logs, dosages) for day, logs in _logs_by_day(patient.logs).items()}

    def counts_from(s):
        start_of_day = datetime.combine(s.date, time.min)
        if s.created_at is not None and s.created_at.date() == s.date:
            return s.created_at
        return start_of_day

    by_day = defaultdict(list)
    for s in patient.sessions:
        if s.date is not None:
            by_day[s.date].append(s)

    status = {}
    for day, sessions in by_day.items():
        unused = list(rounds.get(day, []))
        # Earliest-added session first, each taking the earliest round it can count.
        for s in sorted(sessions, key=lambda s: (counts_from(s), s.session_id)):
            start = next((t for t in unused if t >= counts_from(s)), None)
            if start is not None:
                unused.remove(start)
                status[s.session_id] = "attended"
            elif day > today:
                status[s.session_id] = "upcoming"
            elif day == today:
                status[s.session_id] = "today"
            else:
                status[s.session_id] = "missed"
    return status


def log_history(patient, max_sessions=10):
    """([(day, logs), ...] newest session first, total number of sessions)."""
    days = _logs_by_day(patient.logs)
    newest = sorted(days, reverse=True)[:max_sessions]
    history = [(day, sorted(days[day], key=lambda log: (log.logged_at, log.log_id))) for day in newest]
    return history, len(days)
