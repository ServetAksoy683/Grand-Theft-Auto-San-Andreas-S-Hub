# S-Vibe

GTA SA Android icin ekran sonrasi efekt eklentisi: **bloom, FXAA, keskinlestirme, sinema renk tonlamasi
(filmic + golge mavi / isik turuncu), vignette, film greni** ve istege bagli gunes huzmesi.
Oyunun kendi shader'larina dokunmaz, her karenin sonunda ustune ek gecis cizer.

## Nasil calisir
- Fastman92 plugin loader `libplugin*.so` dosyalarini yukleyip `OnPluginLoad()` cagirir (S-Executor ile ayni yol).
- Oyun EGL'i Java'da kullandigi icin `eglSwapBuffers` sistem kutuphanelerinden gecer; eklenti yuklu tum
  kutuphanelerin GOT tablosundaki bu girdiyi yamalar (inline hook yok, kod yamasi yok).
- Cizim bittikten sonra ekran dokuya kopyalanir, efektler uygulanir, GL durumu eski haline getirilip swap yapilir.

## Derleme (GitHub Actions, telefondan)
1. Termux'ta: `pkg install git` ; repoyu klonla, bu dosyalari icine kopyala, `git add . && git commit -m svibe && git push`
   (parola yerine GitHub **Personal Access Token** kullan).
2. GitHub > **Actions** > son calisma > **Artifacts** > `libplugin_svibe` indir.
3. Zip icinden `armeabi-v7a/libplugin_svibe.so` al.

(Yerel derleme: NDK'li bir ortamda `ANDROID_NDK_HOME=... ./build.sh armeabi-v7a`)

## Kurulum
1. MT Manager ile APK'yi ac, `lib/armeabi-v7a/` icine `libplugin_svibe.so` dosyasini ekle.
   Adi **`libplugin` ile baslamali**, yoksa yuklenmez.
2. APK'yi imzala, kur.
3. Oyunu ac. Ayar dosyasi ilk acilista olusur:
   `/sdcard/Android/data/com.rockstargames.gtasa/files/svibe.cfg`

## Sorun giderme
`adb logcat -s SVibe` (ya da Termux'ta `logcat -s SVibe`) ciktisinda su satirlari ara:
- `S-Vibe aktif, N GOT girdisi yamalandi`  -> kanca takildi (N >= 1 olmali)
- `hicbir kutuphanede ... bulunamadi`      -> kanca takilamadi, logu bana at
- `shader derlenemedi ...`                 -> cihaz GPU'su bir shader'i reddetti, logu bana at
- Siyah ekran / cokme: `preset=off` yaz, ya da eklentiyi APK'dan cikar.

## Sinirlar
Derinlik tamponu olmadigi icin SSAO, gercek golge, ray tracing, arac fari/lamba kalitesi **yoktur**.
Gunes huzmesi (`rays`) sabit bir ekran noktasindan cizilir, gunesin gercek konumunu bilmez.
