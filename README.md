# S-Vibe v2

GTA SA Android icin eklenti. Oyunun kendi shader'larina ve veri tablolarina mudahale eder.

## Neler yapar
| Ozellik | Nasil |
|---|---|
| Bloom, FXAA, keskinlestirme, sinema tonlamasi, vignette, gren | Her karenin sonunda ekran uzerine ek gecis |
| **Gun saatine gore renk tonu** | Oyun saatini okur: gun dogumu pembe-turuncu, ogle notr, gun batimi turuncu, gece mavi + daha guclu parlama |
| **Gercekci su** | Oyunun su shader'i calisirken yeniden yazilir: 5 katmanli dalga normali, Fresnel yansima, gokyuzu yansimasi, gunes parlamasi (gun batiminda turuncu), kopuk. Hata olursa oyunun kendi suyuna otomatik doner |
| **Gokyuzu / isik / bulut / su rengi** | Oyunun zaman-renk tablosu (CTimeCycle) yeniden yazilir: sabah, ogle, aksam, gece ayri; yagmurlu/bulutlu havada etki azalir |
| **Gorus mesafesi** | Tablodaki far clip ve sis baslangici `farclip` kadar buyur |
| **Gece lambalari** | Yer isigi parlakligi gece `night_lights` kat artar, ay buyur |
| **Lamba / trafik isigi mesafesi** | `RegisterCorona` fonksiyonuna kucuk bir kanca; cizim mesafesi `corona_range` kat artar |
| **Doku netligi** | Anisotropik filtre (16x) + trilinear. Yol, cimen, zemin uzakta da net kalir |

## Derleme (GitHub Actions)
Dosyalari repoya koy, push et. Actions > son calisma > Artifacts > `libplugin_svibe` > `armeabi-v7a/libplugin_svibe.so`.
APK'da `lib/armeabi-v7a/` icindeki eski `libplugin_svibe.so` dosyasinin ustune yaz, imzala.

## Ayar dosyasi
`/sdcard/Android/data/com.rockstargames.gtasa/files/svibe.cfg`
Ekran efektleri (bloom, renk...) dosyayi kaydedince aninda yenilenir.
**Su, gokyuzu, mesafe, korona, doku ayarlari icin oyunu kapatip ac.**

## Sorun giderme
`logcat -s SVibe` ciktisi:
- `S-Vibe aktif, N GOT girdisi yamalandi` -> N en az 6 olmali (swap + 5 GL fonksiyonu)
- `gercekci su programi hazir` -> su shader'i takildi
- `su shader'i derlenemedi` / `su programi baglanamadi` -> GPU reddetti, otomatik orijinale donuldu; logu bana at
- `gokyuzu/isik tablosu uygulandi` -> gokyuzu degisti
- `zaman-renk tablosu beklenen duzende degil` -> tablo duzeni farkli, gokyuzu atlandi; logu bana at
- `korona mesafesi xN kancasi takildi` -> lamba mesafesi aktif
- `RegisterCorona prologu beklenenden farkli` -> kanca atlandi (guvenli)
- Oyun acilista coker: `corona_range=1` yaz. Hala coker: `preset=off` yaz (hepsini kapatir).
- Su garip gorunuyorsa: `water=0`.

## Yapamadiklari
- Gercek isin izleme, gercek golge kalitesi, GTA 5 far modeli: motor desteklemiyor.
- Doku degistirme/yukseltme: dokular APK'da degil OBB icindeki `gta3.img` / txd dosyalarinda; o dosyalar olmadan olmaz.
- Lamba mesafesi artisi: kanca dogru yerde ama sonucu cihazda gormek gerekir (isik cizimindeki ek mesafe kontrolleri varsa etki sinirli kalabilir).
- FPS limiti: bu surumde yok.
