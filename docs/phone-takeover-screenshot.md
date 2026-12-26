# Screenshots during DRM takeover

Android's standard ADB screenshot does not see the guest's direct DRM scanout. This helper asks iOS to take its normal screenshot and downloads only the new image from the guest's Data store. It does not read raw scanout or bypass iOS capture policy.

Run it while the supported Samsung phone is in takeover, unlocked, and displaying the intended guest screen:

```sh
oneios-tool phone --serial SERIAL screenshot --out /tmp/oneios-screen.png
```

Use SDR screenshots with thumbnail previews, which iOS saves automatically. In Settings → General → Screen Capture, Full-Screen Previews require an explicit save action; the script intentionally does not tap or dismiss another view. See [Apple's screenshot guide](https://support.apple.com/guide/iphone/take-a-screenshot-iphc872c0115/27/ios/27). The helper currently accepts only one newly persisted DCIM PNG. If no unique PNG is committed within the bounded wait, it returns an error rather than downloading a previously saved image. The screenshot remains in guest Photos.

Do not record benchmark timings during the screenshot, Photos save, or copying. Keep screenshots private unless the owner explicitly asks to share one. No switch to SHM is needed.
