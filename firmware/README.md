# Minimal regulering – firmware og protokoll

Dette er grunnlaget for omstarten: bare temperaturmåling, én regulator på platen,
én PWM-utgang med retning, og et JSON-API. Ingen profiler, ingen EEPROM, ingen
pustesensor, ingen kalibreringstabeller. De kommer tilbake først når denne delen
er målt på benk.

## Struktur

| Fil | Innhold |
| --- | --- |
| `muse_min/muse_min.ino` | Arduino-limet: ADC, PWM, serieport, hovedløkke |
| `muse_min/src/control.*` | Regulator og utgangsvokter. Ren C++, ingen Arduino-avhengighet |
| `muse_min/src/thermistor.*` | Rå ADC-kode til temperatur, med gyldighet som eget felt |
| `muse_min/src/reference.*` | Referansesjekk: oppdager at AREF mangler eller har flyttet seg |
| `muse_min/src/protocol.*` | Linjeprotokollen, parser og formattering |
| `../host_tests/run.sh` | Bygger og kjører vertstestene med g++. Krever ikke Arduino |
| `../tools/muse_monitor.py` | PC-klient: strømmer status, logger jsonl, kjører stegtest |
| `../tools/fluke1524.py` | Referansetermometeret: poller Fluke 1524 over RS-232 uten å blokkere |

Kjernen er med vilje uavhengig av Arduino, slik at den samme koden som kjører på
kortet også kjøres i vertstestene.

## Bygg og last opp

```bash
arduino-cli core install arduino:renesas_uno
arduino-cli compile --fqbn arduino:renesas_uno:minima firmware/muse_min
arduino-cli upload  --fqbn arduino:renesas_uno:minima -p /dev/ttyACM0 firmware/muse_min
```

Pin kjerneversjonen i `sketch.yaml` etter første vellykkede bygg, med versjonen
`arduino-cli core list` viser. Da bygger senere økter mot nøyaktig samme kjerne.

Simulert bygg, uten sensorer tilkoblet:

```bash
arduino-cli compile --fqbn arduino:renesas_uno:minima \
  --build-property "compiler.cpp.extra_flags=-DMUSE_SIMULATE=1" firmware/muse_min
```

## Pinner

Bekreft hver av disse mot kortet før du gir effekt.

| Signal | Pinne | Merknad |
| --- | --- | --- |
| Platetemperatur | A1 | 10 k termistor mot 4,096 V ekstern referanse |
| Rektaltemperatur | A2 | samme målekjede. Måles og logges, styrer ikke regulatoren |
| Kjølevann inn | A3 | måles og logges. Parameteren b i modellen avhenger av den |
| Kjølevann ut | A4 | samme |
| Referansesjekk | A5 | spenningsdeler fra en kjent skinne. Av til den er koblet |
| PWM til DRI0041 | D6 | 500 Hz via `PwmOut` |
| Retning IN3 | D4 | |
| Retning IN4 | D5 | |

Uten ekstern 4,096 V på AREF: bytt `analogReference(AR_EXTERNAL)` til `AR_DEFAULT`
og sett `reference_v` til 5,0 i `ThermistorConfig`.

## Protokoll

Én JSON-linje per melding i begge retninger, 115200 baud. Ingenting annet
skrives til porten, så en logg kan leses maskinelt uten å filtrere bort fritekst.

### Kommandoer fra PC

| Kommando | Virkning |
| --- | --- |
| `{"cmd":"hello"}` | svarer med firmwareversjon |
| `{"cmd":"status"}` | én statuslinje |
| `{"cmd":"stream","value":5}` | status 5 ganger per sekund, `0` slår av |
| `{"cmd":"ping"}` | livstegn fra PC-en |
| `{"cmd":"arm"}` | tillat drift av utgangen. Avvises hvis platemålingen ikke er brukbar |
| `{"cmd":"stop"}` | nuller utgangen umiddelbart og fjerner tillatelsen |
| `{"cmd":"mode","value":"pid"}` | `pid`, `cascade`, `manual` eller `off` |
| `{"cmd":"setpoint","value":33.5}` | platesettpunkt i °C |
| `{"cmd":"manual","value":-10}` | fast pådrag i prosent, kun i manuell modus |
| `{"cmd":"limit","value":20}` | øvre pådrag i begge retninger |
| `{"cmd":"gains","kp":2,"ki":0.1,"kd":0}` | indre sløyfe, plate |
| `{"cmd":"outer","kp":0.8,"ki":0.004}` | ytre sløyfe, kjernetemperatur til platesettpunkt |
| `{"cmd":"rectalfloor","value":15}` | kjernegulv i °C. `-100` slår det av |
| `{"cmd":"refmon","value":8192}` | slår på referansesjekken med forventet rå kode. `0` slår den av |
| `{"cmd":"envelope","min":0,"max":35}` | arbeidsområde for platen i °C. Absoluttgrensene −10 og 50 kan ikke overstyres |
| `{"cmd":"cal","channel":"rectal","enabled":true,"a":…,"b":…,"c":…,"min":0,"max":45}` | kalibreringskurve for én kanal, i RAM |
| `{"cmd":"calsave","label":"A-ICE"}` | skriver settet til kortet, leser tilbake og sammenligner |
| `{"cmd":"calload"}` | henter settet fra kortet igjen |
| `{"cmd":"calget"}` | rapporterer én `cal`-linje per kanal |

Hver kommando besvares med `{"type":"ack","cmd":…,"accepted":true|false,"reason":…}`.
En avvist kommando sier hvorfor. Et svar hører til kommandoen det nevner, så et
livstegn kan aldri kvittere ut noe annet.

### Status fra kortet

Statuslinjen skiller mellom det regulatoren ba om og det som faktisk ble satt:

| Felt | Betydning |
| --- | --- |
| `plate_c`, `rectal_c` | temperatur, eller `null` ved sensorfeil |
| `coolant_in_c`, `coolant_out_c` | kjølevannets temperaturer, med egne gyldighetsfelt |
| `reference`, `reference_raw` | referansesjekkens tilstand: `ok`, `out_of_window` eller `unknown` |
| `plate_valid`, `rectal_valid` | gyldighet som eget felt, aldri kodet inn i verdien |
| `plate_age_ms`, `rectal_age_ms` | alder siden siste gyldige måling |
| `plate_raw`, `rectal_raw` | rå ADC-kode, bevart for etterprøving |
| `setpoint_c` | settpunktet regulatoren bruker nå |
| `requested_pct` | det regulatoren ba om, før begrensning |
| `output_pct` | det som faktisk ble satt på maskinvaren |
| `block` | hvorfor utgangen ikke drives, eller `none` |
| `block_mask` | alle aktive årsaker samtidig, som bitmaske |
| `armed`, `mode`, `limit_pct`, `kp`, `ki`, `kd` | tilstand og parametre |
| `plate_setpoint_c` | hva den indre sløyfa faktisk sikter platen mot |
| `rectal_floor_c`, `floor_active` | kjernegulvet, og om det holder kjølingen tilbake akkurat nå |
| `envelope_hold` | platen er utenfor operatørens arbeidsområde, og retningen ut av det er nektet |
| `outer_kp`, `outer_ki` | den ytre sløyfas parametre |
| `cal`, `plate_cal`, `rectal_cal` | hvilken kalibrering som gjelder, og om kanalen bruker en kurve eller modellen |
| `fw`, `proto`, `sim`, `uptime_ms` | identitet: firmware, protokoll, simulert eller benk |

Positivt pådrag varmer, negativt kjøler. Fortegnskonvensjonen har snudd to
ganger i prosjektets historie, så den er låst med en test.

## Sikkerhetsregler i koden

- Ved oppstart er systemet stoppet. Utgangen kan ikke drives før `arm`.
- `arm` avvises hvis platemålingen er ugyldig, for gammel eller utenfor arbeidsområdet.
  Å starte og å fortsette er to forskjellige spørsmål: en kjøring kan ikke startes utenfor
  arbeidsområdet, men en kjøring som driver ut av det stoppes ikke, se under.
- Arbeidsområdet er 5–45 °C som standard. Gulvet på 5 °C er en dyregrense: en benkkjøring
  uten dyr kan senke det med `envelope`, men aldri forbi −10 og 50 °C, som ligger fast i
  koden. Under null rimer platen og følerne.
- Operatørens arbeidsområde er en retningsklamring, ikke en sperre. Er platen under gulvet,
  kan utgangen varme men ikke kjøle; over taket omvendt. Statuslinjens `envelope_hold`
  sier når det holder. Det ble rettet 21.12.2026 etter at simuleringen viste at en sperre
  gjorde det motsatte av hensikten: med platekonvolutt fra 30 °C og kjernemål 25 °C nullet
  sperren utgangen, platen drev mot romtemperatur, og kjernen fulgte ned til 21 °C — altså
  kaldere enn noe mål noen hadde bedt om, fordi en stoppet maskin ikke kan varme.
- Bare absoluttgrensene −10 og 50 °C stopper maskinen (`plate_out_of_range`). Utenfor dem
  stoler vi ikke nok på målingen til å regulere på den.
- Enhver sperre nuller utgangen i samme steg, uten filtrering eller nedrampning.
- Den harde grensen settes til slutt, etter all annen beregning, så en senket
  grense virker fra neste steg.
- En sperre stanser aldri målingen. Måling og logging løper videre, slik at
  sperren kan oppheves av seg selv når signalet er tilbake.
- `stop` fjerner tillatelsen, så en ny start er en bevisst handling.
- Standard øvre pådrag er 20 %. Hev det bevisst når kjølevannet er bekreftet.
- Er referansesjekken på og utenfor vinduet, blokkeres utgangen og `arm` avvises.

### Referansesjekken

Alle temperaturer måles mot ADC-referansen. Står `AR_EXTERNAL` uten at 4,096 V
faktisk er koblet til AREF, blir avlesningene feil uten å se feil: 17. desember
2026 leste platen 2,38 °C med `plate_valid=true` mens den faktisk holdt 21,7 °C.

Sjekken trenger en spenningsdeler fra en kjent skinne inn på A5. Med riktig
referanse gir deleren alltid samme rå kode. Slå den på slik:

1. Koble deleren, for eksempel to like motstander fra 3,3 V til jord, midtpunktet til A5.
2. Les av `reference_raw` i statuslinjen med referansen på plass.
3. Send den verdien tilbake: `{"cmd":"refmon","value":<avlest kode>}`.

Deretter gir et avvik over omtrent 200 koder `block=reference_lost`, utgangen
nulles, og `arm` avvises til referansen er tilbake.

## Benkprosedyre, første gang

1. Kjør vertstestene: `host_tests/run.sh`. De skal være grønne før flashing.
2. Flash kortet uten last tilkoblet. Bekreft `{"type":"event","event":"boot"}`.
3. `python3 tools/muse_monitor.py -p <PORT> --watch 20`. Se at begge
   temperaturene er plausible, at `block` er `not_armed` og `output_pct` er 0.
4. Mål utgangen med oscilloskop eller multimeter før Peltier kobles til.
   Bekreft 0 % ved oppstart, og i begge retninger etter et lite manuelt steg.
5. Koble last og kjølevann. Kjør en sekvens og logg forløpet, for eksempel
   `--sequence "0:30,-15:180,0:180,15:180" --limit 15 --run-id C1 --flow midt`.
   Metadata som `--run-id`, `--flow`, `--coolant-c`, `--mass-g` og `--calibration`
   skrives som egen linje i loggen, slik at filen står alene.
6. Først da gir det mening å se på regulatorparametrene.

## Referansetermometer (Fluke 1524)

Instrumentet er den kalibrerte referansen all temperaturkalibrering hviler på.
Det snakker SCPI over RS-232 på minijack-porten: 9600 baud, 8N1. En DB9-kabel
følger med, så PC-en trenger en USB-til-seriell-adapter.

Det har ingen strømmemodus, så avlesningene polles. `tools/fluke1524.py` er en
tilstandsmaskin, ikke en blokkerende lesing: den sender én `READ? <kanal>` når
linja er ledig, tømmer det som har kommet, og leverer en avlesning først når
hele linja er inne. Platesløyfa logger på 5 til 10 Hz og skal aldri stoppe opp
mens referansen svarer.

Målt mot instrumentet 18.12.2026: det svarer på 0,1 til 0,4 sekunder med siste
måling, men måler bare omtrent én gang i sekundet. Polling raskere enn 1 Hz gir
altså samme verdi om igjen, ikke mer informasjon.

Instrumentet avslutter svarene med `\r` alene, uten linjeskift. En vanlig
`readline()` venter derfor til tidsavbruddet hver eneste gang. Klienten deler
linjer på både `\r` og `\n`, så den går klar av det.

Begge loggene havner i samme fil, med `dir: "ref"` på referanseavlesningene og
PC-klokka som felles tidsstempel. Da slipper vi å synkronisere to logger i
etterkant:

```
python3 tools/muse_monitor.py -p <PORT> --ref-port <REF-PORT> --ref-channels 1 \
    --sequence "0:30,-15:180,0:180" --limit 15 --run-id A3
```

Tre ting instrumentet selv setter grenser for. Termopar virker bare på kanal 1,
så den kalibrerte proben og et termopar kan ikke leses samtidig.

En kanal uten probe svarer `0.0,OL`, altså et tall fulgt av et flagg. Et tall
med et ord etter seg logges som ugyldig, for her er tallet en plassholder.
Tier kanalen helt, logges det som `error: "timeout"` etter tre sekunder, slik
at taushet ikke ser ut som en manglende prøve.

Og et instrument som nettopp er slått på er stille en stund og sender så noen
`0.000` før ekte verdier kommer. De kan ikke bare forkastes som nuller, for
0,000 °C er nøyaktig det et isbad leser, og isbadet er lavpunktet i hele
kalibreringen. Avlesningene de første femten sekundene merkes derfor med
`warmup`, slik at de logges, men holdes utenfor kalibreringskurven.

Porten åpnes med DTR og RTS lave. Forbindelsen er tretråds, så styrelinjene
bærer ingenting, men noen instrumenter nullstiller seg når de settes høye.

## Sensorkalibrering

Kanalene `plate`, `rectal`, `coolant_in` og `coolant_out` kan hver ha sin egen
kurve. Formen er Steinhart-Hart over motstanden, `1/T = a + b·ln(R) + c·ln(R)³`,
med T i kelvin. Uten kurve brukes den fysiske betamodellen, så et kort som aldri
er kalibrert leser fortsatt temperaturer. Statuslinjen sier hvilken av de to som
gjelder, for hver kanal.

Selve tilpasningen gjøres på PC-en, der det er plass til minste kvadraters
metode og et plott å se på. Kortet lagrer koeffisienter og bruker dem.

Tre ting er bygget inn med vilje.

En kurve bærer med seg temperaturområdet den er målt over, og en avlesning
utenfor det området rapporteres som ugyldig i stedet for å ekstrapoleres.
`applyCalibration()` i den gamle firmwaren regnet glatt videre utenfor området,
og ingenting nedstrøms kunne se forskjell. Området må derfor dekke hele
arbeidsområdet til platen med litt margin.

Ingenting kvitteres på en skriving alene. `calsave` skriver, leser tilbake,
sammenligner byte for byte, og tolker så bytene som faktisk står på kortet.
Først da svarer den `accepted: true`. Sammenligningen er ikke overflødig ved
siden av CRC-en: et kort som har en eldre, gyldig kalibrering og ikke tar imot
nye skrivinger ville ellers svart at lagringen gikk bra, mens kortet i
virkeligheten brukte de gamle koeffisientene under den nye merkelappen.

Og en kurve kan bare slås på med alle fem tallene i samme kommando, så en
halvveis angitt kalibrering aldri går i drift. Et lagret sett som ikke består
fornuftssjekken forkastes helt ved innlesing, så en mislykket lagring ikke kan
komme tilbake etter en reset og blinde en kanal.

### Benkprosedyre for ett punkt

1. Begge prober i samme bad, i samme dybde, og rør om.
2. Logg med referansen i samme fil:
   `--ref-port <FLUKE> --ref-channels 1 --log logs/A-<punkt>.jsonl --run-id A-<punkt>`
3. Vent til differansen mellom probene står stille. Driver den, står probene i
   hvert sitt lag i badet, og punktet måler beholderen og ikke proben.
4. Gjenta for hvert punkt, tilpass kurven på PC-en, og send `cal` og `calsave`.
5. `calget` etterpå, og sjekk at `stored` er `true` for kanalen.

## Kaskaderegulering av kjernetemperatur

I `cascade` er det kjernetemperaturen som reguleres, og platen er den indre
sløyfa. Den ytre sløyfa regner ut et platesettpunkt, den indre følger det.

Settpunktet starter på kjernemålet og skyves derfra så langt platens
arbeidsområde tillater. Det er den avgjørende detaljen: fordi det avledede
settpunktet klamres inn i `plate_min_c` til `plate_max_c`, er arbeidsområdet en
reell grense for hva dyret omgis av, ikke bare et råd til den indre sløyfa.
Statuslinjen rapporterer både kjernemålet (`setpoint_c`) og det avledede
platesettpunktet (`plate_setpoint_c`), så de to kan aldri forveksles i en logg.

Den ytre sløyfa har egne parametre, fordi kjernen er en tregere prosess enn
platen bak sine målte 158 sekunder. Standard er kp 2,0 og ki 0,006, valgt i en
robusthetssveip over tolv tenkelige kjernenoder (platekobling 0,04–0,6 W/K, varmekapasitet
52–208 J/K): kp 2 er aldri den dårligste, mens kp 5 vinner i de løst koblede tilfellene og
taper i de tett koblede. Endelige tall settes når del D har gitt `C_m` og `U_pm`.

Ytre `kd` virker nå. Den ble tatt imot og ignorert fram til 21.12.2026, og en innstilling
som kan skrives og i stillhet ikke gjør noe er samme slags feil som den tapte rektalgrensen.
Den hjelper lite mot denne prosessen — kjernen er for treg og glatt til at det er mye å
forutse — men den gjør nå det den sier.

### Hva simuleringen mot den målte plantmodellen viste

`host_tests/test_cascade_sim.cpp` kjører den ekte regulatoren mot FOPDT-modellen fra
17.12.2026 med en anslått kjernenode. To funn gjelder maskinvaren, ikke reguleringen:

- **20 % pådrag rekker ikke til 37 °C.** Med målt varmeforsterkning 0,74 °C/% ligger platens
  eget maksimum på omtrent 21 + 14,8 = 35,8 °C, under kjernemålet, så sløyfa metter og
  stopper rundt 33. Enhver kjøring som skal holde en kjerne over ca. 30 °C trenger hevet
  grense. Gjenoppvarmingstesten kjører derfor på 40 %.
- **Undersvinget bestemmes av dyret, ikke av sløyfa.** Over de samme tolv kjernenodene går
  det fra 0,6 til 5,4 °C uansett hvilke ytre parametre man velger. Nominelt er det 1,7 °C.
- **Kjernen kryper omtrent to grader under gulvet før den snur.** Gulvet kan først slå inn
  når kjernen alt er under det, og da er platen fortsatt kald med elleve sekunders dødtid i
  lufta. Sett derfor gulvet et par grader over den virkelige grensen inntil del D gir
  koblingstallet som trengs til et foroverkoblet ledd.
- Og et fysisk poeng som er lett å gå i: en plate klamret på konvoluttgulvet holder *ikke*
  kjernen der. Dyret taper også varme til rommet, så 0,1·(30 − T) = 0,02·(T − 21) gir
  T = 28,5 °C mot et konvoluttgulv på 30. Konvolutten binder platen, og gjennom den kjernen,
  men ikke til samme tall.

### Kjernegulvet

Under gulvet kan utgangen varme, men aldri kjøle. Det gjelder i alle moduser, og
så lenge kjernemålingen er brukbar.

Varming heller enn stopp er med vilje: en stopp etterlater dyret kaldt uten noe
som henter det tilbake. Gulvet er derfor en klamring, ikke en sperre, og
systemet fortsetter å kjøre mens det holder. Begge integratorene rulles tilbake
fra kjøleretningen mens gulvet holder, så et opplagret kjølebehov ikke slippes
løs i det øyeblikket kjernen kommer over gulvet igjen.

**Dyrets absolutte kjernegrense er 14 °C** (Truls, 21.12.2026). Et gulv under den beskytter
ikke noe noen ville beskyttet, så kortet nekter å lagre det, og verten nekter å sende det.
Regelen ligger i `rectalFloorAcceptable()` i `control.h`, ikke i skissen, fordi en regel som
avgjør om et dyr er beskyttet ikke hører hjemme i limet.

**Anbefalt gulv er 16 °C.** Mot de tolv tenkelige kjernenodene krøp den kaldeste kjernen til
15,73 °C, altså 1,73 °C klaring til grensen. Her ligger en overraskelse verdt å kjenne til:
dype gulv er langt mer tilgivende enn milde. En plate som holder kjernen på 14 °C i et rom på
21 ligger selv på 12,6 °C, altså under kjernen, så platen trenger nesten ikke snu. En plate
som skal holde kjernen på 30 må opp på 35,4, en reversering på fem grader gjennom elleve
sekunders dødtid. Det er derfor gulvtesten på 30 °C viser to graders kryping mens gulvtesten
på 16 °C viser et par tideler.

Gulvet er av fra start og må settes bevisst. Et standardtall ville vært en
grense ingen hadde valgt, som beskyttet noe ingen hadde sjekket. Derfor nekter
`cascade` å armere før gulvet er satt, og `arm` svarer `no_rectal_floor_set` i
stedet for å skylde på platemålingen.

Dette er regelen den gamle firmwaren mistet. Profilen bar en
`rectal_override_target` som aldri nådde kortet, så grensen fantes bare i GUI-ets
forestilling om hva kortet gjorde.

### Kjøre kaskaden fra PC-en

```
python3 tools/muse_monitor.py -p COM3 --cascade 33 --floor-c 16 \
    --plate-min-c 15 --plate-max-c 40 --limit 40 --seconds 3600 \
    --log logs/E-KASKADE.jsonl --run-id E1 --mass-g 28
```

`--floor-c` er obligatorisk. Verten setter gulvet, **leser det tilbake ut av en
statuslinje**, og armerer først når kortet melder samme tall. En kvittering sier at
kommandoen ble forstått; statuslinjen sier hva regulatoren faktisk holder. Det er to
forskjellige påstander, og det ligger et dyr på forskjellen. Kjøringen avbrytes av seg selv
hvis kjernemålingen faller ut eller kortet begynner å blokkere.
