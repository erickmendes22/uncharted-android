# Android signing

The Android workflow uses the repository secrets `ELDEN_KEYSTORE_BASE64` and `ELDEN_KEYSTORE_PASSWORD`. These names are shared by the ports that use this signing certificate. Never commit a keystore, a password, or a Base64 copy.

The development signing key was previously public. Its certificate is retained for update compatibility. Removing tracked copies does not revoke previously distributed copies.

After a history cleanup, fetch a fresh clone and reapply local changes without merging the old branch history.
