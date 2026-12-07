"""Station API: what the ESP32 station (and the simulator page) call.

GET /api/next?card=CARD001
    The next exercise for the patient with this card.
    200 {"done": false, "first_name": "Pat", "dosage_id": 5, "exercise": "Goblet squats",
         "type": "strength", "set": 1, "set_in_round": 1, "sets": 2, "reps": 15, "load_lb": 10.0,
         "minutes": null}
        set is the number to log; it keeps counting up when the patient does the plan again the same
        day (3, 4, ... for a 2-set exercise). set_in_round is the one to show (1 or 2).
    200 {"done": true, "first_name": "Pat", "no_plan": false}      done for today: one round of the
                                                                    plan per session booked today
                                                                    (1 if none is booked)
                                                                    (no_plan: true = nothing assigned yet)
    404 {"error": "unknown_card", "message": "..."}

POST /api/log      JSON body, e.g. {"card": "CARD001", "dosage_id": 5, "set": 1, "reps": 15, "load_lb": 10}
    Strength: send reps (and load_lb). Cardio: send minutes. Mobility: send neither.
    Anything left out is filled in from the plan, so a plain "confirm" only needs card + dosage_id.
    "set" is optional too: left out, the server uses the next set number.
    Sending the same set again (e.g. a retry after a dropped connection) updates it instead of
    adding a duplicate.
    200 {"ok": true, "log_id": 12, "set": 1, "updated": false}
    400 {"error": "bad_value" / "bad_dosage" / "bad_request", "message": "..."}
    404 {"error": "unknown_card", "message": "..."}

Replies are small, flat JSON so the ESP32 can read them with ArduinoJson.
"""
import hmac
import math
import os
from datetime import date, datetime, time

from flask import Blueprint, jsonify, request

from database.extensions import db
from database.models import Dosage, ExerciseLog, Patient

from .progress import session_status
from .routes import normalize_card

api = Blueprint("api", __name__, url_prefix="/api")


@api.before_request
def _check_api_key():
    """If the API_KEY environment variable is set, stations must send it as an X-API-Key header.
    Not set = no check (handy for the simulator page and local testing)."""
    expected = os.environ.get("API_KEY")
    if expected and not hmac.compare_digest(request.headers.get("X-API-Key", ""), expected):
        return _error(401, "unauthorized", "Missing or wrong X-API-Key.")


# ---------- helpers ----------

def _error(status, code, message):
    return jsonify(error=code, message=message), status


def _patient_for_card(value):
    card = normalize_card(value) if isinstance(value, str) else None
    if card is None:
        return None
    return db.session.execute(db.select(Patient).where(Patient.card_uid == card)).scalar_one_or_none()


def _first_name(patient):
    parts = (patient.name or "").split()
    return parts[0] if parts else ""


def _start_of_today():
    return datetime.combine(date.today(), time.min)


def _sets_required(dosage):
    """Strength exercises have several sets; cardio and mobility count as a single set."""
    return dosage.sets if dosage.exercise_type == "strength" and dosage.sets else 1


def _sets_done_today(patient_id):
    """{dosage_id: number of different sets logged today} for one patient."""
    query = (
        db.select(ExerciseLog.dosage_id, db.func.count(db.distinct(ExerciseLog.set_number)))
        .where(ExerciseLog.patient_id == patient_id, ExerciseLog.logged_at >= _start_of_today())
        .group_by(ExerciseLog.dosage_id)
    )
    return dict(db.session.execute(query).all())


def _last_set_today(patient_id):
    """{dosage_id: highest set number logged today} for one patient."""
    query = (
        db.select(ExerciseLog.dosage_id, db.func.max(ExerciseLog.set_number))
        .where(ExerciseLog.patient_id == patient_id, ExerciseLog.logged_at >= _start_of_today())
        .group_by(ExerciseLog.dosage_id)
    )
    return {dosage_id: last or 0 for dosage_id, last in db.session.execute(query).all()}


def _active_plan(patient):
    return sorted((d for d in patient.dosages if d.is_active), key=lambda d: (d.position, d.dosage_id))


def _may_start_round(patient, rounds_done):
    """Whether the patient may start another round of their plan today: one round per session
    booked for today that they haven't attended yet (see progress.session_status). With no session
    booked today they still get one round, so a walk-in isn't turned away."""
    today = date.today()
    booked_today = [s for s in patient.sessions if s.date == today]
    if not booked_today:
        return rounds_done == 0
    status = session_status(patient, today=today)
    return any(status.get(s.session_id) == "today" for s in booked_today)


def _due_today(patient, plan, last_set):
    """{dosage_id: set number to log next} for the exercises still due in today's current round.
    Empty = nothing left to do today.

    A round is one pass through the whole plan, and a patient can do one round per session booked
    for today (see _may_start_round). Set numbers keep counting up through the day (a 2-set
    exercise logs sets 1-2 in the first round and 3-4 in the second), so a later round never
    overwrites an earlier one. A round that has started can always be finished."""
    if not plan:
        return {}
    rounds_done = min(last_set.get(d.dosage_id, 0) // _sets_required(d) for d in plan)
    in_progress = any(last_set.get(d.dosage_id, 0) > rounds_done * _sets_required(d) for d in plan)
    if not in_progress and not _may_start_round(patient, rounds_done):
        return {}
    return {
        d.dosage_id: last_set.get(d.dosage_id, 0) + 1
        for d in plan
        if last_set.get(d.dosage_id, 0) < (rounds_done + 1) * _sets_required(d)
    }


def _save_set(patient, dosage, set_number, reps, load_lb, minutes, elapsed_s=None):
    """Log one set. If that set was already logged today (e.g. a retry), update it instead of adding
    a duplicate. Returns True if an existing log was updated. The caller commits.
    elapsed_s: how long the set took (station: 1st tap to 2nd tap); None leaves it as it was."""
    log = db.session.execute(
        db.select(ExerciseLog).where(
            ExerciseLog.patient_id == patient.patient_id,
            ExerciseLog.dosage_id == dosage.dosage_id,
            ExerciseLog.set_number == set_number,
            ExerciseLog.logged_at >= _start_of_today(),
        )
    ).scalars().first()
    updated = log is not None
    if log is None:
        log = ExerciseLog(patient=patient, dosage=dosage, set_number=set_number)
        db.session.add(log)
    log.reps, log.load_lb, log.minutes = reps, load_lb, minutes
    if elapsed_s is not None:
        log.elapsed_s = elapsed_s
    log.logged_at = datetime.now()
    return log, updated


def _read_number(data, key, whole):
    """Optional JSON number, 0 or more. Missing or null -> None. Raises ValueError otherwise."""
    value = data.get(key)
    if value is None:
        return None
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value):
        raise ValueError(f"{key} must be a number.")
    if value < 0:
        raise ValueError(f"{key} must be 0 or more.")
    if whole:
        if value != int(value):
            raise ValueError(f"{key} must be a whole number.")
        return int(value)
    return float(value)


# ---------- endpoints ----------

@api.get("/next")
def next_exercise():
    if not request.args.get("card"):
        return _error(400, "missing_card", "Add ?card=<card ID> to the URL.")
    patient = _patient_for_card(request.args["card"])
    if patient is None:
        return _error(404, "unknown_card", "This card isn't assigned to a patient.")

    plan = _active_plan(patient)
    due = _due_today(patient, plan, _last_set_today(patient.patient_id))
    for dosage in plan:
        if dosage.dosage_id in due:
            set_number = due[dosage.dosage_id]
            return jsonify(
                done=False,
                first_name=_first_name(patient),
                dosage_id=dosage.dosage_id,
                exercise=dosage.exercise,
                type=dosage.exercise_type,
                set=set_number,
                set_in_round=(set_number - 1) % _sets_required(dosage) + 1,
                sets=_sets_required(dosage),
                reps=dosage.reps,
                load_lb=dosage.load_lb,
                minutes=dosage.minutes,
            )
    return jsonify(done=True, first_name=_first_name(patient), no_plan=not plan)


@api.get("/plan")
def plan():
    """The patient's whole active plan in order (used by the UNO Q station on a card tap).

    GET /api/plan?card=CARD001
    200 {"first_name": "Pat", "exercises": [{"dosage_id": 5, "exercise": "Goblet squats",
         "type": "strength", "sets": 2, "reps": 15, "load_lb": 10.0, "minutes": null,
         "next_set": 1}, ...]}
    404 {"error": "unknown_card", ...}

    next_set is the set number to log next: 1, or higher if the patient already logged sets of
    that exercise today. due is true for the exercises left in the current round (see _due_today).
    When a round is done and another session is booked for today, the next round starts and every
    exercise is due again, with next_set counting on (3, 4, ... for a 2-set exercise). All false =
    done for today. The station sends dosage_id and set numbers back to POST /api/workout.
    """
    if not request.args.get("card"):
        return _error(400, "missing_card", "Add ?card=<card ID> to the URL.")
    patient = _patient_for_card(request.args["card"])
    if patient is None:
        return _error(404, "unknown_card", "This card isn't assigned to a patient.")
    dosages = _active_plan(patient)
    last_set = _last_set_today(patient.patient_id)
    due = _due_today(patient, dosages, last_set)
    return jsonify(
        first_name=_first_name(patient),
        exercises=[
            dict(dosage_id=d.dosage_id, exercise=d.exercise, type=d.exercise_type, sets=d.sets,
                 reps=d.reps, load_lb=d.load_lb, minutes=d.minutes,
                 next_set=last_set.get(d.dosage_id, 0) + 1, due=d.dosage_id in due)
            for d in dosages
        ],
    )


@api.post("/log")
def log_set():
    data = request.get_json(silent=True)
    if not isinstance(data, dict):
        return _error(400, "bad_request", "Send a JSON object with Content-Type: application/json.")

    patient = _patient_for_card(data.get("card"))
    if patient is None:
        return _error(404, "unknown_card", "This card isn't assigned to a patient.")

    try:
        dosage_id = _read_number(data, "dosage_id", whole=True)
        set_number = _read_number(data, "set", whole=True)
        reps = _read_number(data, "reps", whole=True)
        load_lb = _read_number(data, "load_lb", whole=False)
        minutes = _read_number(data, "minutes", whole=True)
    except ValueError as error:
        return _error(400, "bad_value", str(error))

    dosage = db.session.get(Dosage, dosage_id) if dosage_id is not None else None
    if dosage is None or dosage.patient_id != patient.patient_id or not dosage.is_active:
        return _error(400, "bad_dosage", "That exercise isn't in this patient's current plan.")

    # Keep only the values that fit this exercise type; anything left out comes from the plan.
    if dosage.exercise_type == "strength":
        reps = dosage.reps if reps is None else reps
        load_lb = dosage.load_lb if load_lb is None else load_lb
        minutes = None
    elif dosage.exercise_type == "cardio":
        minutes = dosage.minutes if minutes is None else minutes
        reps = load_lb = None
    else:  # mobility: just "done"
        reps = load_lb = minutes = None

    if set_number is None:
        set_number = _sets_done_today(patient.patient_id).get(dosage.dosage_id, 0) + 1
    elif set_number < 1:
        return _error(400, "bad_value", "set must be 1 or more.")

    log, updated = _save_set(patient, dosage, set_number, reps, load_lb, minutes)
    db.session.commit()

    return jsonify(ok=True, log_id=log.log_id, set=set_number, updated=updated)


@api.post("/workout")
def log_workout():
    """Whole workout in one call (used by the UNO Q station).

    POST {"card": "DEADBEEF", "sets": [{"dosage_id": 5, "set": 1, "value": 15}, ...]}
    One entry per set. dosage_id and set come from GET /api/plan (dosage_id, next_set onwards).
    value: reps (strength; load comes from the plan), minutes (cardio), 1 = done (mobility).
    value 0 = skipped: nothing is logged for that set.
    seconds (optional): how long the set took, from the station's 1st tap (preview) to its 2nd tap
    (log), e.g. {"dosage_id": 5, "set": 1, "value": 15, "seconds": 95}.
    Sending the same workout again (a retry after a dropped connection) updates those sets
    instead of adding duplicates. An exercise removed from the plan after the card tap is still
    logged, since the patient did it.
    200 {"ok": true, "logged": 3, "updated": 0, "skipped": 1}     logged = new sets saved
    400 {"error": "bad_request" / "bad_value" / "bad_dosage", ...}  nothing is saved
    404 {"error": "unknown_card", ...}
    """
    data = request.get_json(silent=True)
    if not isinstance(data, dict):
        return _error(400, "bad_request", "Send a JSON object with Content-Type: application/json.")
    patient = _patient_for_card(data.get("card"))
    if patient is None:
        return _error(404, "unknown_card", "This card isn't assigned to a patient.")

    entries = data.get("sets")
    if not isinstance(entries, list) or not all(isinstance(entry, dict) for entry in entries):
        return _error(400, "bad_value", "sets must be a list of {dosage_id, set, value} objects.")
    rows = []
    try:
        for entry in entries:
            dosage_id = _read_number(entry, "dosage_id", whole=True)
            set_number = _read_number(entry, "set", whole=True)
            value = _read_number(entry, "value", whole=True)
            seconds = _read_number(entry, "seconds", whole=True)
            if dosage_id is None or set_number is None or value is None:
                raise ValueError("Each set needs dosage_id, set and value.")
            if set_number < 1:
                raise ValueError("set must be 1 or more.")
            rows.append((dosage_id, set_number, value, seconds))
    except ValueError as error:
        return _error(400, "bad_value", str(error))

    dosages = {d.dosage_id: d for d in patient.dosages}
    if any(row[0] not in dosages for row in rows):
        return _error(400, "bad_dosage", "That exercise isn't in this patient's plan.")

    logged = updated = skipped = 0
    for dosage_id, set_number, value, seconds in rows:
        if value == 0:
            skipped += 1
            continue
        dosage = dosages[dosage_id]
        if dosage.exercise_type == "strength":
            reps, load_lb, minutes = value, dosage.load_lb, None
        elif dosage.exercise_type == "cardio":
            reps, load_lb, minutes = None, None, value
        else:  # mobility: just "done"
            reps = load_lb = minutes = None
        _, was_update = _save_set(patient, dosage, set_number, reps, load_lb, minutes, seconds)
        if was_update:
            updated += 1
        else:
            logged += 1
    db.session.commit()
    return jsonify(ok=True, logged=logged, updated=updated, skipped=skipped)
