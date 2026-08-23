#!/usr/bin/python3

import traceback
import sys
import gi

gi.require_version('FPrint', '2.0')
from gi.repository import FPrint, GLib

# Exit with error on any exception, included those happening in async callbacks
sys.excepthook = lambda *args: (traceback.print_exception(*args), sys.exit(1))

ctx = GLib.main_context_default()

c = FPrint.Context()
c.enumerate()
devices = c.get_devices()

d = devices[0]
del devices

assert d.get_driver() == "elanmoc2"
assert not d.has_feature(FPrint.DeviceFeature.CAPTURE)
assert d.has_feature(FPrint.DeviceFeature.IDENTIFY)
assert d.has_feature(FPrint.DeviceFeature.VERIFY)
assert d.has_feature(FPrint.DeviceFeature.DUPLICATES_CHECK)
assert d.has_feature(FPrint.DeviceFeature.STORAGE)
# The sensor only answers the "finger info" command right after a successful
# match, returning a short error reply otherwise, so the stored prints cannot
# be enumerated on demand and the driver does not offer listing.
assert not d.has_feature(FPrint.DeviceFeature.STORAGE_LIST)
assert d.has_feature(FPrint.DeviceFeature.STORAGE_DELETE)
assert d.has_feature(FPrint.DeviceFeature.STORAGE_CLEAR)

d.open_sync()


def enroll_progress(*args):
    print("finger status: ", d.get_finger_status())
    print('enroll progress: ' + str(args))


RETRY_DOMAIN = GLib.quark_to_string(FPrint.device_retry_quark())


def is_retry(err):
    return isinstance(err, GLib.Error) and err.domain == RETRY_DOMAIN


def verify_with_retry(p):
    # A recoverable scan problem (finger off-centre, sensor damp, ...) ends the
    # operation with a retry report, so the caller starts a new verify. That is
    # the same contract every other match-on-chip driver follows.
    while True:
        try:
            return d.verify_sync(p)
        except GLib.Error as e:
            if not is_retry(e):
                raise
            print('verify needs another try: ' + e.message)


def identify_done(dev, res):
    global identified, identify_retry
    try:
        identify_match, identify_print = dev.identify_finish(res)
    except GLib.Error as e:
        if not is_retry(e):
            raise
        print('identify needs another try: ' + e.message)
        identify_retry = True
        return
    print('identification done: ', identify_match, identify_print)
    assert identify_match.equal(identify_print)
    identified = True


print("clearing device storage")
d.clear_storage_sync()

print("enrolling one finger")
assert d.get_finger_status() == FPrint.FingerStatusFlags.NONE
template = FPrint.Print.new(d)
template.set_finger(FPrint.Finger.LEFT_INDEX)
enrolled = d.enroll_sync(template, None, enroll_progress, None)
assert d.get_finger_status() == FPrint.FingerStatusFlags.NONE
print("enroll done")
del template

print("verifying the enrolled finger")
verify_res, verify_print = verify_with_retry(enrolled)
print(f"verify done, {verify_res}, {verify_print}")
assert verify_res
del verify_print

# The duplicate is only detected once the enroll stages are over, so it costs
# no extra finger press. The sensor assigns storage slots itself, so the
# colliding finger cannot be swapped out part way through an enroll; the driver
# reports the duplicate and leaves storage untouched instead.
print("attempting to enroll the same finger again")
template = FPrint.Print.new(d)
template.set_finger(FPrint.Finger.LEFT_INDEX)
duplicate_reported = False
try:
    d.enroll_sync(template, None, enroll_progress, None)
except GLib.Error as e:
    assert e.matches(FPrint.DeviceError.quark(), FPrint.DeviceError.DATA_DUPLICATE), \
        f"expected DATA_DUPLICATE, got {e}"
    duplicate_reported = True
    print("duplicate correctly reported: " + e.message)
assert duplicate_reported, "re-enrolling the same finger should report a duplicate"
del template

print("verifying the original finger still works after the duplicate attempt")
verify_res, verify_print = verify_with_retry(enrolled)
print(f"verify done, {verify_res}, {verify_print}")
assert verify_res
del verify_print

new_enrolled = enrolled

print("identifying the enrolled finger")
identified = False
deserialized = FPrint.Print.deserialize(new_enrolled.serialize())
assert deserialized.equal(new_enrolled)

while not identified:
    identify_retry = False
    d.identify([deserialized], callback=identify_done)
    while not identified and not identify_retry:
        ctx.iteration(True)
del deserialized

print("delete the enrolled finger")
d.delete_print_sync(new_enrolled)

del new_enrolled
d.close_sync()
del d
del c
del ctx
