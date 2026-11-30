# The guest-time profile's marks for AC3 (ps1/tests/ps1.mk ac3-prof, a -DPS1_PROF build): count calls per field.
# Addresses are Psy-Q library functions in ACE3.BIN as AC3's owner's symbol list names them (recomp/
# psyq_symbols.json: VSync, PutDispEnv, DrawSync, DrawOTag, PutDrawEnv) [guess for the LWT build: the LWT change
# is at 0x80025178 only; the run's function rows show whether each is reached]. Test-only config, our own.
PATCH_ENTRY = {a: 'ps1_prof_fn(c, 0x%08xu);' % a for a in (0x800a2098, 0x800a89c4, 0x800a8194, 0x800a8788, 0x800a87f8)}
