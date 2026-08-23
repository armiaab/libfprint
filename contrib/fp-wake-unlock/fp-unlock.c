/*
 * fp-unlock -- unlock the desktop session when an enrolled finger is presented.
 *
 * GNOME only arms the fingerprint reader once its unlock *prompt* is on screen.
 * With the lock shield still up -- straight after Super+L, after the screen
 * blanks, or right after a resume -- nothing is listening, so touching the
 * reader does nothing at all. This daemon fills that gap: whenever a graphical
 * session reports itself locked it keeps a verification running through fprintd,
 * and unlocks the session as soon as an enrolled finger matches.
 *
 * Keeping that verification running *across* a suspend is what turns one touch
 * into both a wake and an unlock. fprintd holds a delay inhibitor on sleep and
 * calls fp_device_suspend(), which parks the elanmoc2 driver with the sensor
 * still in match mode and makes libfprint enable USB remote wakeup. The finger
 * that wakes the machine is therefore already matched by the time
 * fp_device_resume() runs, and the verification completes without a second
 * touch. Releasing the reader at suspend would defeat that: the re-claim makes
 * the driver reset the device on open, which throws the pending match away.
 *
 * It runs as root so that it can unlock a session on the user's behalf without a
 * polkit prompt.
 *
 * Written against sd-bus rather than GDBus because it is resident for the whole
 * uptime of the machine: sd-bus is single-threaded and libsystemd is already
 * mapped by pid 1, journald and logind, so this process adds a couple of hundred
 * kilobytes rather than a few megabytes and one thread rather than four. Its
 * timers are given deliberately loose accuracy so the kernel can batch their
 * wakeups with other timers instead of waking the CPU on its own.
 *
 * Security note: a match here unlocks the session directly; it does not go
 * through the session's PAM stack, and the retry limit below is this daemon's
 * own. That is the same trust model as GNOME's own fingerprint unlock, but the
 * policy lives here rather than in PAM.
 *
 * Build: make          (needs gcc and systemd-devel / libsystemd-dev)
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <systemd/sd-bus.h>
#include <systemd/sd-event.h>

#define LOGIND          "org.freedesktop.login1"
#define LOGIND_PATH     "/org/freedesktop/login1"
#define LOGIND_MANAGER  "org.freedesktop.login1.Manager"
#define LOGIND_SESSION  "org.freedesktop.login1.Session"
#define DBUS_PROPERTIES "org.freedesktop.DBus.Properties"

#define FPRINT              "net.reactivated.Fprint"
#define FPRINT_MANAGER_PATH "/net/reactivated/Fprint/Manager"
#define FPRINT_MANAGER      "net.reactivated.Fprint.Manager"
#define FPRINT_DEVICE       "net.reactivated.Fprint.Device"
#define FPRINT_ERR_NO_PRINTS FPRINT ".Error.NoEnrolledPrints"

/* How long to wait before re-arming after a failed scan, so that a finger left
 * resting on the sensor does not spin the loop. */
#define RETRY_DELAY_MS 700
/* Consecutive non-matches tolerated before backing off, and for how long. */
#define MAX_FAILURES 10
#define COOLDOWN_MS  60000
/* Retry delay when the reader is claimed by something else (GNOME, sudo, ...).
 * Short at first, so that a lock is armed before a suspend can follow it. */
#define BUSY_RETRY_MS     500
#define BUSY_RETRY_MAX_MS 4000

/* Touched while a scan is armed. fp-lock-suspend waits for it before
 * suspending, so that the machine never sleeps with the sensor unarmed. */
#define ARMED_DIR  "/run/fp-unlock"
#define ARMED_FLAG ARMED_DIR "/armed"

#define streq(a, b) (strcmp ((a), (b)) == 0)

typedef struct Unlocker Unlocker;

struct Unlocker
{
  sd_bus           *bus;
  sd_event         *event;

  /* The session we are currently unlocking for, and the user it belongs to.
   * NULL whenever no session is locked. */
  char             *session_path;
  char             *username;

  /* Set while the fprintd device is claimed. */
  char             *device_path;
  sd_bus_slot      *verify_slot;
  bool              verifying;

  unsigned          failures;
  unsigned          busy_delay;

  sd_event_source  *timer;
  void            (*pending_fn) (Unlocker *);
};

static void start_verify (Unlocker *u);
static void resync (Unlocker *u);

/* --------------------------------------------------------------- cleanup */

static inline void
msg_unrefp (sd_bus_message **m)
{
  sd_bus_message_unref (*m);
}

static inline void
err_freep (sd_bus_error *e)
{
  sd_bus_error_free (e);
}

#define _cleanup_msg_ __attribute__((cleanup (msg_unrefp))) sd_bus_message *
#define _cleanup_err_ __attribute__((cleanup (err_freep))) sd_bus_error

static void
log_msg (const char *fmt, ...)
{
  va_list args;

  va_start (args, fmt);
  fputs ("fp-unlock: ", stdout);
  vprintf (fmt, args);
  fputc ('\n', stdout);
  fflush (stdout);
  va_end (args);
}

/* ----------------------------------------------------------------- timers */

static void
cancel_pending (Unlocker *u)
{
  u->pending_fn = NULL;
  if (u->timer != NULL)
    sd_event_source_set_enabled (u->timer, SD_EVENT_OFF);
}

static int
on_timer (sd_event_source *s, uint64_t usec, void *userdata)
{
  Unlocker *u = userdata;
  void (*fn) (Unlocker *) = u->pending_fn;

  (void) usec;

  u->pending_fn = NULL;
  sd_event_source_set_enabled (s, SD_EVENT_OFF);
  if (fn != NULL)
    fn (u);

  return 0;
}

static void
schedule (Unlocker *u, unsigned delay_ms, void (*fn) (Unlocker *))
{
  uint64_t now_us, accuracy_us;

  cancel_pending (u);
  u->pending_fn = fn;

  if (sd_event_now (u->event, CLOCK_MONOTONIC, &now_us) < 0)
    return;

  /* Nothing here is latency sensitive, so let the kernel coalesce these
   * wakeups with whatever else is due around the same time. */
  accuracy_us = (uint64_t) delay_ms * 100;      /* a tenth of the delay */
  if (accuracy_us < 50 * 1000)
    accuracy_us = 50 * 1000;
  else if (accuracy_us > 5 * 1000 * 1000)
    accuracy_us = 5 * 1000 * 1000;

  if (u->timer == NULL)
    {
      if (sd_event_add_time (u->event, &u->timer, CLOCK_MONOTONIC,
                             now_us + (uint64_t) delay_ms * 1000, accuracy_us,
                             on_timer, u) < 0)
        return;
      return;
    }

  sd_event_source_set_time (u->timer, now_us + (uint64_t) delay_ms * 1000);
  sd_event_source_set_time_accuracy (u->timer, accuracy_us);
  sd_event_source_set_enabled (u->timer, SD_EVENT_ONESHOT);
}

/* ----------------------------------------------------------------- logind */

typedef struct
{
  char type[32];
  char class[32];
  bool remote;
  bool locked;
} SessionProps;

/* Every session property this daemon looks at, in a single round trip. */
static int
read_session_props (Unlocker *u, const char *path, SessionProps *out)
{
  _cleanup_err_ error = SD_BUS_ERROR_NULL;
  _cleanup_msg_ reply = NULL;
  int r;

  memset (out, 0, sizeof (*out));

  r = sd_bus_call_method (u->bus, LOGIND, path, DBUS_PROPERTIES, "GetAll",
                          &error, &reply, "s", LOGIND_SESSION);
  if (r < 0)
    return r;

  r = sd_bus_message_enter_container (reply, SD_BUS_TYPE_ARRAY, "{sv}");
  if (r < 0)
    return r;

  for (;;)
    {
      const char *key, *contents;
      char kind;

      r = sd_bus_message_enter_container (reply, SD_BUS_TYPE_DICT_ENTRY, "sv");
      if (r <= 0)
        break;

      r = sd_bus_message_read (reply, "s", &key);
      if (r < 0)
        return r;

      /* Check the variant's payload type before reading it, so that a property
       * we did not expect cannot desynchronise the parse. */
      r = sd_bus_message_peek_type (reply, &kind, &contents);
      if (r < 0)
        return r;

      if (streq (key, "Type") && streq (contents, "s"))
        {
          const char *v;
          r = sd_bus_message_read (reply, "v", "s", &v);
          if (r >= 0)
            snprintf (out->type, sizeof (out->type), "%s", v);
        }
      else if (streq (key, "Class") && streq (contents, "s"))
        {
          const char *v;
          r = sd_bus_message_read (reply, "v", "s", &v);
          if (r >= 0)
            snprintf (out->class, sizeof (out->class), "%s", v);
        }
      else if (streq (key, "Remote") && streq (contents, "b"))
        {
          int v = 0;
          r = sd_bus_message_read (reply, "v", "b", &v);
          if (r >= 0)
            out->remote = v;
        }
      else if (streq (key, "LockedHint") && streq (contents, "b"))
        {
          int v = 0;
          r = sd_bus_message_read (reply, "v", "b", &v);
          if (r >= 0)
            out->locked = v;
        }
      else
        {
          r = sd_bus_message_skip (reply, "v");
        }

      if (r < 0)
        return r;

      r = sd_bus_message_exit_container (reply);
      if (r < 0)
        return r;
    }

  return sd_bus_message_exit_container (reply);
}

/* Find the local graphical session that currently wants unlocking, if any. */
static bool
find_locked_session (Unlocker *u, char **out_path, char **out_user)
{
  _cleanup_err_ error = SD_BUS_ERROR_NULL;
  _cleanup_msg_ reply = NULL;
  const char *sid, *user, *seat, *path;
  uint32_t uid;
  int r;

  r = sd_bus_call_method (u->bus, LOGIND, LOGIND_PATH, LOGIND_MANAGER,
                          "ListSessions", &error, &reply, "");
  if (r < 0)
    {
      log_msg ("cannot list sessions: %s", error.message ?: strerror (-r));
      return false;
    }

  r = sd_bus_message_enter_container (reply, SD_BUS_TYPE_ARRAY, "(susso)");
  if (r < 0)
    return false;

  while (sd_bus_message_read (reply, "(susso)", &sid, &uid, &user, &seat,
                              &path) > 0)
    {
      SessionProps p;

      if (read_session_props (u, path, &p) < 0)
        continue;
      if (p.remote || !p.locked)
        continue;
      if (!streq (p.class, "user"))
        continue;
      if (!streq (p.type, "wayland") && !streq (p.type, "x11") &&
          !streq (p.type, "mir"))
        continue;

      *out_path = strdup (path);
      *out_user = strdup (user);
      return *out_path != NULL && *out_user != NULL;
    }

  return false;
}

static void
unlock_session (Unlocker *u)
{
  _cleanup_err_ error = SD_BUS_ERROR_NULL;
  int r;

  if (u->session_path == NULL)
    return;

  r = sd_bus_call_method (u->bus, LOGIND, u->session_path, LOGIND_SESSION,
                          "Unlock", &error, NULL, "");
  if (r < 0)
    log_msg ("could not unlock the session: %s", error.message ?: strerror (-r));
}

/* ---------------------------------------------------------------- fprintd */

static void
set_armed (bool armed)
{
  if (armed)
    {
      int fd;

      /* systemd's RuntimeDirectory= normally provides this; create it anyway
       * so the daemon also works when run by hand. */
      if (mkdir (ARMED_DIR, 0755) < 0 && errno != EEXIST)
        return;
      fd = open (ARMED_FLAG, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
      if (fd >= 0)
        close (fd);
    }
  else
    {
      unlink (ARMED_FLAG);
    }
}

static void
verify_stop_only (Unlocker *u)
{
  u->verifying = false;
  set_armed (false);

  if (u->device_path != NULL)
    sd_bus_call_method (u->bus, FPRINT, u->device_path, FPRINT_DEVICE,
                        "VerifyStop", NULL, NULL, "");
}

static void
release_device (Unlocker *u)
{
  if (u->device_path == NULL)
    return;

  sd_bus_call_method (u->bus, FPRINT, u->device_path, FPRINT_DEVICE, "Release",
                      NULL, NULL, "");

  u->verify_slot = sd_bus_slot_unref (u->verify_slot);
  free (u->device_path);
  u->device_path = NULL;
}

static void
stop_verify (Unlocker *u)
{
  cancel_pending (u);
  verify_stop_only (u);
  release_device (u);
}

static int
on_verify_status (sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
  Unlocker *u = userdata;
  const char *result;
  int done = 0;

  (void) ret_error;

  if (sd_bus_message_read (m, "sb", &result, &done) < 0)
    return 0;

  if (streq (result, "verify-match"))
    {
      log_msg ("match; unlocking session");
      stop_verify (u);
      unlock_session (u);
      return 0;
    }

  if (!done)
    return 0;

  /* The scan finished without a match, or the reader dropped out. */
  verify_stop_only (u);

  if (streq (result, "verify-disconnected"))
    {
      log_msg ("reader disconnected; will re-claim");
      release_device (u);
      schedule (u, BUSY_RETRY_MS, start_verify);
      return 0;
    }

  u->failures++;
  if (u->failures >= MAX_FAILURES)
    {
      log_msg ("%u failed scans; pausing for %ds", u->failures,
               COOLDOWN_MS / 1000);
      u->failures = 0;
      release_device (u);
      schedule (u, COOLDOWN_MS, start_verify);
      return 0;
    }

  schedule (u, RETRY_DELAY_MS, start_verify);
  return 0;
}

/* Claim the reader for the locked session's user and arm a scan. */
static void
start_verify (Unlocker *u)
{
  _cleanup_err_ error = SD_BUS_ERROR_NULL;
  int r;

  if (u->verifying || u->session_path == NULL)
    return;

  if (u->device_path == NULL)
    {
      _cleanup_msg_ reply = NULL;
      const char *path;

      r = sd_bus_call_method (u->bus, FPRINT, FPRINT_MANAGER_PATH,
                              FPRINT_MANAGER, "GetDefaultDevice", &error,
                              &reply, "");
      if (r < 0)
        {
          log_msg ("no fingerprint device: %s",
                   error.message ?: strerror (-r));
          schedule (u, BUSY_RETRY_MS, start_verify);
          return;
        }

      if (sd_bus_message_read (reply, "o", &path) < 0)
        return;

      u->device_path = strdup (path);
      if (u->device_path == NULL)
        return;

      sd_bus_error_free (&error);
      r = sd_bus_call_method (u->bus, FPRINT, u->device_path, FPRINT_DEVICE,
                              "Claim", &error, NULL, "s", u->username);
      if (r < 0)
        {
          /* Something else holds the reader: GNOME's own unlock prompt, a sudo
           * authentication, another session. Back off and try again; whoever
           * holds it will let go. */
          free (u->device_path);
          u->device_path = NULL;
          log_msg ("reader busy (%s); retrying in %ums",
                   error.message ?: strerror (-r), u->busy_delay);
          schedule (u, u->busy_delay, start_verify);
          u->busy_delay *= 2;
          if (u->busy_delay > BUSY_RETRY_MAX_MS)
            u->busy_delay = BUSY_RETRY_MAX_MS;
          return;
        }

      if (sd_bus_match_signal (u->bus, &u->verify_slot, FPRINT, u->device_path,
                               FPRINT_DEVICE, "VerifyStatus", on_verify_status,
                               u) < 0)
        {
          release_device (u);
          schedule (u, BUSY_RETRY_MS, start_verify);
          return;
        }
    }

  sd_bus_error_free (&error);
  r = sd_bus_call_method (u->bus, FPRINT, u->device_path, FPRINT_DEVICE,
                          "VerifyStart", &error, NULL, "s", "any");
  if (r < 0)
    {
      if (error.name != NULL && streq (error.name, FPRINT_ERR_NO_PRINTS))
        {
          log_msg ("%s has no enrolled prints; standing down", u->username);
          stop_verify (u);
          return;
        }
      log_msg ("cannot start verification (%s); retrying",
               error.message ?: strerror (-r));
      release_device (u);
      schedule (u, BUSY_RETRY_MS, start_verify);
      return;
    }

  u->verifying = true;
  u->busy_delay = BUSY_RETRY_MS;
  set_armed (true);
}

/* ------------------------------------------------------------------ state */

/* Bring the reader in line with whether a session is locked. */
static void
resync (Unlocker *u)
{
  char *path = NULL, *user = NULL;

  if (!find_locked_session (u, &path, &user))
    {
      free (path);
      free (user);
      if (u->session_path != NULL)
        log_msg ("session unlocked; releasing the reader");
      free (u->session_path);
      free (u->username);
      u->session_path = u->username = NULL;
      u->failures = 0;
      stop_verify (u);
      return;
    }

  if (u->session_path == NULL || !streq (path, u->session_path))
    {
      stop_verify (u);
      free (u->session_path);
      free (u->username);
      u->session_path = path;
      u->username = user;
      u->failures = 0;
      u->busy_delay = BUSY_RETRY_MS;
      log_msg ("session for %s locked; watching the reader", u->username);
    }
  else
    {
      free (path);
      free (user);
    }

  start_verify (u);
}

static int
on_session_properties (sd_bus_message *m, void *userdata, sd_bus_error *e)
{
  const char *iface;
  bool relevant = false;
  int r;

  (void) e;

  if (sd_bus_message_read (m, "s", &iface) < 0)
    return 0;
  if (!streq (iface, LOGIND_SESSION))
    return 0;

  /* changed properties */
  if (sd_bus_message_enter_container (m, SD_BUS_TYPE_ARRAY, "{sv}") < 0)
    return 0;
  for (;;)
    {
      const char *key;

      r = sd_bus_message_enter_container (m, SD_BUS_TYPE_DICT_ENTRY, "sv");
      if (r <= 0)
        break;
      if (sd_bus_message_read (m, "s", &key) >= 0 && streq (key, "LockedHint"))
        relevant = true;
      sd_bus_message_skip (m, "v");
      sd_bus_message_exit_container (m);
    }
  sd_bus_message_exit_container (m);

  /* invalidated properties */
  if (!relevant &&
      sd_bus_message_enter_container (m, SD_BUS_TYPE_ARRAY, "s") >= 0)
    {
      const char *key;

      while (sd_bus_message_read (m, "s", &key) > 0)
        if (streq (key, "LockedHint"))
          relevant = true;
      sd_bus_message_exit_container (m);
    }

  if (relevant)
    resync (userdata);

  return 0;
}

static int
on_session_new (sd_bus_message *m, void *userdata, sd_bus_error *e)
{
  (void) m; (void) e;

  resync (userdata);
  return 0;
}

static int
on_prepare_for_sleep (sd_bus_message *m, void *userdata, sd_bus_error *e)
{
  Unlocker *u = userdata;
  int going_to_sleep = 0;

  (void) e;

  if (sd_bus_message_read (m, "b", &going_to_sleep) < 0)
    return 0;

  if (going_to_sleep)
    {
      /* Deliberately keep the verification running. fprintd suspends the
       * device underneath it, which leaves the sensor armed and enables USB
       * remote wakeup; the touch that wakes the machine is then the same touch
       * that unlocks it. */
      if (u->verifying)
        log_msg ("suspending with the sensor armed");
      else
        log_msg ("suspending, but no scan is armed; "
                 "90-fp-wake-arm will have to arm it");
    }
  else
    {
      log_msg ("resumed");
      /* fprintd resumes the device and the verification carries on. Only step
       * in if it did not survive -- resync() is a no-op otherwise. */
      if (!u->verifying)
        resync (u);
    }

  return 0;
}

static int
on_quit (sd_event_source *s, const struct signalfd_siginfo *si, void *userdata)
{
  Unlocker *u = userdata;

  (void) s; (void) si;

  stop_verify (u);
  sd_event_exit (u->event, 0);
  return 0;
}

int
main (void)
{
  Unlocker u = { 0 };
  sigset_t mask;
  int r;

  if (geteuid () != 0)
    {
      log_msg ("must run as root (it unlocks sessions on the user's behalf)");
      return 1;
    }

  r = sd_event_default (&u.event);
  if (r < 0)
    {
      log_msg ("cannot create an event loop: %s", strerror (-r));
      return 1;
    }

  r = sd_bus_open_system (&u.bus);
  if (r < 0)
    {
      log_msg ("cannot reach the system bus: %s", strerror (-r));
      return 1;
    }

  r = sd_bus_attach_event (u.bus, u.event, SD_EVENT_PRIORITY_NORMAL);
  if (r < 0)
    {
      log_msg ("cannot attach the bus to the event loop: %s", strerror (-r));
      return 1;
    }

  u.busy_delay = BUSY_RETRY_MS;

  /* Session object paths vary, so match on the interface and filter inside. */
  r = sd_bus_match_signal (u.bus, NULL, LOGIND, NULL, DBUS_PROPERTIES,
                           "PropertiesChanged", on_session_properties, &u);
  if (r >= 0)
    r = sd_bus_match_signal (u.bus, NULL, LOGIND, LOGIND_PATH, LOGIND_MANAGER,
                             "PrepareForSleep", on_prepare_for_sleep, &u);
  if (r >= 0)
    r = sd_bus_match_signal (u.bus, NULL, LOGIND, LOGIND_PATH, LOGIND_MANAGER,
                             "SessionNew", on_session_new, &u);
  if (r < 0)
    {
      log_msg ("cannot subscribe to logind: %s", strerror (-r));
      return 1;
    }

  sigemptyset (&mask);
  sigaddset (&mask, SIGINT);
  sigaddset (&mask, SIGTERM);
  sigprocmask (SIG_BLOCK, &mask, NULL);
  sd_event_add_signal (u.event, NULL, SIGINT, on_quit, &u);
  sd_event_add_signal (u.event, NULL, SIGTERM, on_quit, &u);

  resync (&u);
  sd_event_loop (u.event);

  set_armed (false);
  return 0;
}
