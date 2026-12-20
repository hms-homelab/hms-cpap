import { Component, NgZone, OnInit, OnDestroy, inject } from '@angular/core';
import { LiveService } from '../../services/live.service';
import { CommonModule } from '@angular/common';
import { FormsModule } from '@angular/forms';
import { TranslatePipe, TranslateService } from '@ngx-translate/core';
import { Subject, Subscription, merge, of, timer } from 'rxjs';
import { switchMap, takeUntil, takeWhile, tap } from 'rxjs/operators';
import { RouterLink } from '@angular/router';
import { CpapApiService, CpapDashStreamStatus, RemoteStatus, SleepBridge, UpdateStatus } from '../../services/cpap-api.service';
import { SleepBridgeWatch } from '../../services/sleepbridge-watch';
import { localModelOfFrame, remoteOfFrame, streamOfFrame } from '../setup/bridge-setup';
import { RemoteAccessComponent } from '../../components/remote/remote-access.component';
import { usageTargetHoursOf } from '../dashboard/card-data';
import { BridgeSourceComponent } from '../../components/bridge-source/bridge-source.component';
import { HaOwnerNoticeComponent } from '../../components/ha-owner/ha-owner-notice.component';
import { bridgeInUse } from '../../components/bridge-source/bridge-source-model';
import { UpdateFlowService } from '../../services/update-flow.service';
import { AppConfig, As11BleStatus, withoutAs11Machine } from '../../models/config.model';
import { sourceImage } from '../../utils/source-image';
import { showLocalModelSection } from './local-model';
import { cpapdashTokenSaved, disconnectOutcome, DisconnectLine } from './cpapdash-disconnect';

@Component({
  selector: 'app-settings',
  standalone: true,
  imports: [CommonModule, FormsModule, RouterLink, TranslatePipe, BridgeSourceComponent, HaOwnerNoticeComponent,
            RemoteAccessComponent],
  template: `
    <div class="settings">
      <h2>{{ 'settings.title' | translate }}</h2>

      <div *ngIf="loading" class="loading">{{ 'settings.loading' | translate }}</div>
      <div *ngIf="error" class="error">{{ error }}</div>

      <form *ngIf="config" (ngSubmit)="save()">

        <!-- Section 1: Data Source -->
        <div class="section">
          <div class="section-header" (click)="toggle('source')">
            <span class="chevron" [class.open]="open['source']">&#9654;</span>
            {{ 'settings.source.heading' | translate }}
          </div>
          <div class="section-body" *ngIf="open['source']">
            <!-- SDD-022: two questions. Where the files come from, and what
                 wrote them. One field answering both is why a Prisma or Sefam
                 owner had to hand-edit config.json to select their machine. -->
            <p class="devices-link" *ngIf="config.transport !== 'local'">
              <a routerLink="/devices">{{ 'settings.devicesLink' | translate }}</a>
            </p>
            <!-- SDD-073 D10: the Sleep Bridges seen here, each one click from
                 being the source. Follows the bridges' events on the watch
                 socket, never a timer. -->
            <div class="bridges" *ngIf="bridges.length">
              <b>{{ 'settings.source.bridges.title' | translate }}</b>
              <app-bridge-source *ngFor="let b of bridges; trackBy: trackBridge"
                                 [sender]="b.sender" [cardRoot]="b.card_root || ''"
                                 [cardFormat]="b.card_format || ''" [head]="true" [online]="b.online"
                                 [inUse]="bridgeInUse(b.card_root)" [restart]="true" />
              <small class="hint" *ngIf="bridgesWatchClosed">
                {{ 'settings.source.bridges.closed' | translate }}
                <button type="button" class="link-btn" (click)="watchBridges()">
                  {{ 'settings.source.bridges.reconnect' | translate }}</button>
              </small>
            </div>
            <label>
              {{ 'settings.source.transport' | translate }}
              <span class="transport-row">
                <select [(ngModel)]="config.transport" name="transport"
                        (ngModelChange)="onTransportChange($event)">
                  <option value="ezshare">{{ 'settings.source.ezshare' | translate }}</option>
                  <option value="flashair">{{ 'settings.source.flashair' | translate }}</option>
                  <option value="local">{{ 'settings.source.local' | translate }}</option>
                </select>
                <!-- The chosen card's picture; the select beside it names it. -->
                <img *ngIf="sourceImage(config.transport) as src" class="transport-img" [src]="src"
                     alt="" width="48" height="48" />
              </span>
            </label>
            <!-- A folder takes every format. An ez Share takes ResMed and, since
                 SDD-031, a Sefam S.Box card in its slot, and since SDD-060 a
                 Luna's; not a Löwenstein, which answers the ez Share with error
                 601. -->
            <label *ngIf="config.transport === 'local'">
              {{ 'settings.source.format' | translate }}
              <select [(ngModel)]="config.format" name="format">
                <option value="resmed">ResMed</option>
                <option value="lowenstein">Löwenstein Prisma</option>
                <option value="sefam">Sefam S.Box</option>
                <option value="bmc">{{ 'settings.source.bmc' | translate }}</option>
                <option value="philips">{{ 'settings.source.philips' | translate }}</option>
                <option value="resvent">Resvent iBreeze</option>
              </select>
            </label>
            <label *ngIf="config.transport === 'ezshare'">
              {{ 'settings.source.format' | translate }}
              <select [(ngModel)]="config.format" name="format_ezshare">
                <option value="resmed">ResMed</option>
                <option value="sefam">Sefam S.Box</option>
                <option value="bmc">{{ 'settings.source.bmc' | translate }}</option>
                <option value="philips">{{ 'settings.source.philips' | translate }}</option>
              </select>
            </label>
            <!-- A FlashAir reads a ResMed card, and a Luna's or a Sefam's the
                 way an ez Share does: through a copy of the card. -->
            <label *ngIf="config.transport === 'flashair'">
              {{ 'settings.source.format' | translate }}
              <select [(ngModel)]="config.format" name="format_flashair">
                <option value="resmed">ResMed</option>
                <option value="sefam">Sefam S.Box</option>
                <option value="bmc">{{ 'settings.source.bmc' | translate }}</option>
              </select>
            </label>
            <!-- SDD-060 D5: over an ez Share a Luna session appears once the
                 mask is off, never during it. -->
            <small class="hint" *ngIf="config.transport === 'ezshare' && config.format === 'bmc'">
              {{ 'settings.source.bmcEzshareHint' | translate }}
            </small>
            <!-- SDD-095 D6: an iBreeze writes a session only when it has ended. -->
            <small class="hint" *ngIf="config.format === 'resvent'">
              {{ 'settings.source.resventHint' | translate }}
            </small>
            <!-- hms-cpap does not decrypt: a DreamStation 2 card is read only
                 when its files are plain. -->
            <small class="hint" *ngIf="config.format === 'philips'">
              {{ 'settings.source.philipsHint' | translate }}
            </small>
            <!-- SDD-080 D7: an encrypted DreamStation 2 card is read through the
                 user's own OSCAR. Three fields, each checked on save. -->
            <div class="oscar-block" *ngIf="config.format === 'philips' && oscar">
              <b>{{ 'settings.source.oscar.title' | translate }}</b>
              <!-- SDD-081 D9: OSCAR here, or on a home PC through the helper. -->
              <div class="oscar-where" role="radiogroup" [attr.aria-label]="'settings.source.oscar.title' | translate">
                <label class="radio"><input type="radio" name="oscar_where" value="here" [(ngModel)]="oscarWhere" />
                  {{ 'settings.source.oscar.whereHere' | translate }}</label>
                <label class="radio"><input type="radio" name="oscar_where" value="helper" [(ngModel)]="oscarWhere" />
                  {{ 'settings.source.oscar.whereHelper' | translate }}</label>
              </div>
              <ng-container *ngIf="oscarWhere === 'helper'">
                <small class="hint">{{ 'settings.source.oscar.helperDesc' | translate }}</small>
                <ol class="oscar-steps" *ngIf="!oscarHelper?.remembered">
                  <li>{{ 'settings.source.oscar.helperStep1' | translate }}</li>
                  <li>{{ 'settings.source.oscar.helperStep2' | translate }}</li>
                  <li>{{ 'settings.source.oscar.helperStep3' | translate:{ address: hostAddress, port: oscarStreamPort } }}</li>
                </ol>
                <div class="oscar-helper-line" *ngIf="oscarHelper?.remembered && oscarHelper as h">
                  <i class="fa-solid fa-desktop" aria-hidden="true"></i>
                  <span>{{ 'settings.source.oscar.helperIs' | translate:{ name: h.name } }}</span>
                  <small class="hint" [class.ok]="h.connected" [class.warn]="h.update">
                    {{ (h.update ? 'settings.source.oscar.helperUpdate'
                        : (h.connected ? 'settings.source.oscar.helperConnected' : 'settings.source.oscar.helperOffline'))
                       | translate:{ name: h.name } }}</small>
                  <a routerLink="/devices">{{ 'settings.source.oscar.helperOnDevices' | translate }}</a>
                </div>
                <small class="hint" *ngIf="!oscarHelper?.remembered">{{ 'settings.source.oscar.helperNone' | translate }}</small>
              </ng-container>
              <ng-container *ngIf="oscarWhere === 'here'">
              <small class="hint">{{ 'settings.source.oscar.desc' | translate }}</small>
              <small class="hint warn" *ngIf="oscarContainerised">{{ 'settings.source.oscar.containerShort' | translate }}</small>
              <fieldset class="oscar-fields" [disabled]="oscarContainerised">
              <label>
                {{ 'settings.source.oscar.program' | translate }}
                <input type="text" [(ngModel)]="oscar.program" name="oscar_program"
                       [placeholder]="oscarFound || '/usr/bin/OSCAR20'" />
                <small class="hint" *ngIf="oscarFound && oscar.program === oscarFound && !oscarCheck">
                  {{ 'settings.source.oscar.found' | translate }}</small>
                <small class="hint" *ngIf="oscarCheck?.program?.state as st" [class.warn]="st !== 'ok'" [class.ok]="st === 'ok'">
                  {{ ('settings.source.oscar.program_' + st) | translate }}</small>
              </label>
              <label>
                {{ 'settings.source.oscar.dataDir' | translate }}
                <input type="text" [(ngModel)]="oscar.data_dir" name="oscar_data_dir"
                       placeholder="/home/you/Documents/OSCAR_Data" />
                <small class="hint" *ngIf="!oscarCheck">{{ 'settings.source.oscar.dataDirHint' | translate }}</small>
                <small class="hint" *ngIf="oscarCheck?.data_dir?.state as st" [class.warn]="st !== 'ok'" [class.ok]="st === 'ok'">
                  {{ ('settings.source.oscar.dataDir_' + st) | translate:{ version: oscarCheck.data_dir.version || '?', schema: oscarCheck.data_dir.schema || '?' } }}</small>
              </label>
              <label>
                {{ 'settings.source.oscar.profile' | translate }}
                <input type="text" [(ngModel)]="oscar.profile" name="oscar_profile" list="oscar-profiles" placeholder="hms-cpap" />
                <datalist id="oscar-profiles">
                  <option *ngFor="let p of oscarProfiles" [value]="p"></option>
                </datalist>
                <small class="hint" *ngIf="!oscarCheck || oscarCheck?.profile?.state === 'ok'">
                  {{ 'settings.source.oscar.profileHint' | translate }}</small>
                <small class="hint warn" *ngIf="oscarCheck?.profile?.state && oscarCheck.profile.state !== 'ok'">
                  {{ ('settings.source.oscar.profile_' + oscarCheck.profile.state) | translate:{ profile: oscar.profile } }}</small>
              </label>
              <div class="oscar-actions">
                <button type="button" class="btn-primary" (click)="saveOscar()" [disabled]="oscarSaving">
                  {{ (oscarSaving ? 'settings.source.oscar.checking' : 'settings.source.oscar.save') | translate }}</button>
                <small class="hint ok" *ngIf="oscarCheck?.ok">{{ 'settings.source.oscar.allGood' | translate }}</small>
              </div>
              </fieldset>
              </ng-container>
            </div>
            <!-- Asked for by the first person to look here for myAir, which will
                 not be the last. myAir cannot BE a source: it returns daily
                 summaries only, with no waveforms, events, sessions or
                 oximetry, so an install pointed at it would have no charts, no
                 events explorer, no reports and no sleep staging. -->
            <small class="hint source-note">
              {{ 'settings.source.notePre' | translate }}
              <strong>{{ 'settings.myair.heading' | translate }}</strong>
              {{ 'settings.source.notePost' | translate }}
            </small>
            <label *ngIf="config.transport === 'ezshare'">
              {{ 'settings.source.ezshareUrl' | translate }}
              <input type="text" [(ngModel)]="config.ezshare_url" name="ezshare_url"
                     placeholder="http://192.168.4.1" />
            </label>
            <label class="toggle-row" *ngIf="config.transport === 'ezshare'">
              <input type="checkbox" [(ngModel)]="config.ezshare_range" name="ezshare_range" />
              {{ 'settings.source.rangeDownloads' | translate }}
              <span class="restart-tag">{{ 'settings.tag.restart' | translate }}</span>
            </label>
            <!-- SDD-056: a FlashAir on the home WiFi answers as flashair.local.
                 It carries a ResMed, Luna or Sefam card (the format above). -->
            <label *ngIf="config.transport === 'flashair'">
              {{ 'settings.source.flashairUrl' | translate }}
              <input type="text" [(ngModel)]="config.flashair_url" name="flashair_url"
                     placeholder="http://flashair.local" />
            </label>
            <label *ngIf="config.transport === 'local'">
              {{ 'settings.source.localDir' | translate }}
              <input type="text" [(ngModel)]="config.local_dir" name="local_dir" placeholder="/path/to/sd/DATALOG" />
            </label>
            <!-- SDD-012: applies to EVERY source, unlike local_dir. This is the
                 folder OSCAR and other file-based tools read. -->
            <label>
              {{ 'settings.source.archiveDir' | translate }}
              <span class="required-tag" *ngIf="sourceNeedsArchive()">{{ 'settings.tag.required' | translate }}</span>
              <input type="text" [(ngModel)]="config.archive_dir" name="archive_dir"
                     placeholder="/path/to/CPAPData"
                     [class.field-missing]="archiveDirMissing()" />
              <!-- Ticket 67: an empty value here switches off OSCAR archiving and
                   SleepHQ export silently, while the dashboard keeps filling in
                   normally, so it reads as data loss rather than a missing
                   setting. Mirrors PreflightService::checkArchiveDir. -->
              <!-- The device name is interpolated rather than concatenated, so
                   a language can put it anywhere in the sentence. -->
              <small class="hint warn" *ngIf="archiveDirMissing()">
                {{ 'settings.source.archiveMissing' | translate:{ device: 'Mule and Miner' } }}
              </small>
              <!-- SDD-037 D3 (ticket 129): a local source reads the folder it
                   was given and copies nothing, so the "nights are written
                   here" sentence was wrong for it and sent people looking for
                   a DATALOG that was never going to appear. Their own folder
                   already IS the card copy. -->
              <small class="hint">
                {{ (config.transport === 'local' ? 'settings.source.archiveHintLocal'
                                                 : 'settings.source.archiveHint') | translate }}
              </small>
            </label>
          </div>
        </div>

        <!-- Section: Support log. Not gated on source: every install can be
             asked for its log, which is the whole reason it exists. -->
        <div class="section">
          <div class="section-header" (click)="toggle('logging')">
            <span class="chevron" [class.open]="open['logging']">&#9654;</span>
            {{ 'settings.logging.heading' | translate }}
            <span class="restart-tag">{{ 'settings.tag.restart' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['logging']">
            <p class="hint">
              {{ 'settings.logging.hint' | translate }}
            </p>
            <label class="toggle-row">
              <input type="checkbox" [(ngModel)]="config.logging.enabled" name="logging_enabled" />
              {{ 'settings.logging.enabled' | translate }}
            </label>
            <label>
              {{ 'settings.logging.file' | translate }}
              <input type="text" [(ngModel)]="config.logging.file" name="logging_file"
                     [placeholder]="'settings.logging.filePlaceholder' | translate" />
            </label>
            <label>
              {{ 'settings.logging.rotateMb' | translate }}
              <input type="number" [(ngModel)]="config.logging.max_mb" name="logging_max_mb" />
            </label>
            <label>
              {{ 'settings.logging.keep' | translate }}
              <input type="number" [(ngModel)]="config.logging.keep" name="logging_keep" />
            </label>
          </div>
        </div>

        <!-- Section: O2 Ring Oximetry -->
        <div class="section">
          <div class="section-header" (click)="toggle('o2ring')">
            <span class="chevron" [class.open]="open['o2ring']">&#9654;</span>
            {{ 'settings.o2ring.heading' | translate }}
            <span class="badge" *ngIf="!config.o2ring?.enabled">{{ 'settings.tag.optional' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['o2ring']">
            <p class="devices-link" *ngIf="config.o2ring.enabled">
              <a routerLink="/devices">{{ 'settings.devicesLink' | translate }}</a>
            </p>
            <label class="toggle-row">
              {{ 'settings.o2ring.enabled' | translate }}
              <input type="checkbox" [(ngModel)]="config.o2ring.enabled" name="o2ring_enabled" />
            </label>
            <ng-container *ngIf="config.o2ring.enabled">
              <label>
                {{ 'settings.o2ring.mode' | translate }}
                <select [(ngModel)]="config.o2ring.mode" name="o2ring_mode">
                  <option value="http">{{ 'settings.o2ring.modeHttp' | translate }}</option>
                  <option value="ble">{{ 'settings.o2ring.modeBle' | translate }}</option>
                </select>
              </label>
              <label *ngIf="config.o2ring.mode === 'http'">
                {{ 'settings.o2ring.muleUrl' | translate }}
                <input type="text" [(ngModel)]="config.o2ring.mule_url" name="o2ring_mule_url"
                       placeholder="http://192.168.1.50" />
                <span class="hint">{{ 'settings.o2ring.muleHint' | translate }}</span>
              </label>
              <label *ngIf="config.o2ring.mode === 'ble'">
                <span class="hint" *ngIf="bleStatus === 'checking'">{{ 'settings.o2ring.bleChecking' | translate }}</span>
                <span class="hint" *ngIf="bleStatus === 'ok'" style="color: #4ade80;">{{ 'settings.o2ring.bleOk' | translate }}</span>
                <span class="hint" *ngIf="bleStatus === 'no_adapter'" style="color: #ef4444;">{{ 'settings.o2ring.bleNoAdapter' | translate }}</span>
                <span class="hint" *ngIf="bleStatus === 'not_compiled'" style="color: #fb923c;">{{ 'settings.o2ring.bleNotCompiled' | translate }}</span>
                <span class="hint" *ngIf="bleStatus === 'error'" style="color: #ef4444;">{{ 'settings.o2ring.bleError' | translate }}</span>
                <span class="hint" *ngIf="bleStatus === 'radio_off'" style="color: #fb923c;">{{ 'settings.o2ring.bleRadioOff' | translate }}</span>
                <span class="hint" *ngIf="bleStatus === 'unauthorized'" style="color: #ef4444;">{{ 'settings.o2ring.bleUnauthorized' | translate }}</span>
              </label>
              <ng-container *ngIf="config.o2ring.mode === 'ble'">
                <label class="toggle-row">
                  {{ 'settings.o2ring.setClock' | translate }}
                  <input type="checkbox" [(ngModel)]="config.o2ring.set_clock" name="o2ring_set_clock" />
                </label>
                <p class="hint">{{ 'settings.o2ring.setClockHint' | translate }}</p>
              </ng-container>
            </ng-container>
          </div>
        </div>

        <!-- Section: Ring recordings as files (SDD-103). On by default. Each
             recording goes to the data folder as the CSV the ring's app exports
             (and the ring's own file beside it), for OSCAR and other sleep apps
             to import. Nothing is sent anywhere. Read on page open, not on a timer. -->
        <div class="section">
          <div class="section-header" (click)="toggle('oximetry_files')">
            <span class="chevron" [class.open]="open['oximetry_files']">&#9654;</span>
            {{ 'settings.oximetryFiles.heading' | translate }}
            <span class="badge" *ngIf="!config.download_oximetry?.enabled">{{ 'settings.tag.optional' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['oximetry_files']">
            <label class="toggle-row">
              <input type="checkbox" [(ngModel)]="config.download_oximetry!.enabled" name="download_oximetry_enabled"
                     data-testid="download-oximetry-switch" />
              {{ 'settings.oximetryFiles.switch' | translate }}
            </label>
            <p class="hint">{{ 'settings.oximetryFiles.hint' | translate }}</p>
            <p class="hint" *ngIf="oximetryFiles?.folder">
              {{ 'settings.oximetryFiles.folder' | translate }}
              <code style="display: block; overflow-wrap: anywhere; margin-top: 4px;">{{ oximetryFiles!.folder }}</code>
            </p>
            <ng-container *ngIf="config.download_oximetry?.enabled">
              <button type="button" class="btn-secondary" (click)="writeOximetryPast()" [disabled]="oximetryWriting"
                      data-testid="oximetry-write-past">
                {{ (oximetryWriting ? 'settings.oximetryFiles.writing' : 'settings.oximetryFiles.writePast') | translate }}
              </button>
              <p class="hint" *ngIf="oximetryWritten !== null">
                {{ 'settings.oximetryFiles.written' | translate: { count: oximetryWritten } }}
              </p>
              <p class="hint" *ngIf="oximetryError" style="color: #ef4444;">
                {{ 'settings.oximetryFiles.error' | translate }}
              </p>
            </ng-container>
          </div>
        </div>

        <!-- Section: Garmin SpO2 (SDD-078). The account is a setting, masked
             as the CpapDash token is (D1); its state, the MFA code and the
             fetch button are the Devices page's Garmin card (D4). -->
        <div class="section" *ngIf="config.garmin">
          <div class="section-header" (click)="toggle('garmin')">
            <span class="chevron" [class.open]="open['garmin']">&#9654;</span>
            {{ 'settings.garmin.heading' | translate }}
            <span class="badge" *ngIf="!config.garmin.enabled">{{ 'settings.tag.optional' | translate }}</span>
            <span class="badge connected" *ngIf="config.garmin.enabled && config.garmin.signed_in">{{ 'settings.tag.connected' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['garmin']">
            <p class="section-desc">{{ 'settings.garmin.desc' | translate }}</p>
            <label class="toggle-row">
              <input type="checkbox" [(ngModel)]="config.garmin.enabled" name="garmin_enabled" />
              {{ 'settings.garmin.enabled' | translate }}
            </label>
            <ng-container *ngIf="config.garmin.enabled">
              <label>
                {{ 'settings.garmin.email' | translate }}
                <input type="email" [(ngModel)]="config.garmin.email" name="garmin_email"
                       autocomplete="off" placeholder="name@example.com" />
              </label>
              <label>
                {{ 'settings.garmin.password' | translate }}
                <input type="password" [(ngModel)]="config.garmin.password" name="garmin_password"
                       autocomplete="new-password"
                       [placeholder]="'settings.garmin.passwordPlaceholder' | translate" />
                <small class="hint">{{ 'settings.garmin.passwordHint' | translate }}</small>
              </label>
              <p class="devices-link">
                <a routerLink="/devices">{{ 'settings.devicesLink' | translate }}</a>
              </p>
            </ng-container>
          </div>
        </div>

        <!-- Section: SpO2 desaturations (SDD-001). One number, used for the
             machine's own SpO2 when a night is saved and for the ring's SpO2
             on the session page. -->
        <div class="section">
          <div class="section-header" (click)="toggle('spo2')">
            <span class="chevron" [class.open]="open['spo2']">&#9654;</span>
            {{ 'settings.spo2.heading' | translate }}
          </div>
          <div class="section-body" *ngIf="open['spo2']">
            <label>
              {{ 'settings.spo2.dropPct' | translate }}
              <input type="number" [(ngModel)]="config.desat_drop_pct" name="desat_drop_pct"
                     min="1" max="10" step="0.5" />
              <span class="hint">{{ 'settings.spo2.dropHint' | translate }}</span>
            </label>
          </div>
        </div>

        <!-- Section: AirSense 11 over Bluetooth (SDD-057). The switch is
             config; pairing it, its status and its actions are the Devices
             page's card (SDD-062 D1). -->
        <div class="section" *ngIf="config.airsense11_ble">
          <div class="section-header" (click)="toggle('as11')">
            <span class="chevron" [class.open]="open['as11']">&#9654;</span>
            {{ 'settings.as11.heading' | translate }}
            <span class="badge" *ngIf="!config.airsense11_ble.enabled">{{ 'settings.tag.optional' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['as11']">
            <p class="section-desc">{{ 'settings.as11.desc' | translate }}</p>
            <label class="toggle-row">
              {{ 'settings.as11.enabled' | translate }}
              <input type="checkbox" [(ngModel)]="config.airsense11_ble.enabled" name="as11_enabled" />
            </label>
            <p class="devices-link" *ngIf="config.airsense11_ble.enabled">
              <a routerLink="/devices">{{ 'settings.devicesLink' | translate }}</a>
            </p>
            <!-- #108: the machine the pairing belongs to (only it is used),
                 its pairing lost, and other ResMed machines in range. -->
            <ng-container *ngIf="config.airsense11_ble.enabled && as11Status?.paired">
              <div class="as11-machine">
                <span class="as11-machine-label">{{ 'settings.as11.pairedMachine' | translate }}</span>
                <span class="mono" *ngIf="as11Status!.paired_machine as pm">
                  {{ 'settings.as11.pairedWith' | translate: { serial: pm.serial || ('settings.as11.serialPending' | translate), address: pm.address } }}
                </span>
                <span class="hint" *ngIf="!as11Status!.paired_machine">{{ 'settings.as11.noPairedMachine' | translate }}</span>
              </div>
              <p class="as11-warning" role="status" *ngIf="as11Status!.pairing_lost">
                {{ 'settings.as11.pairingLost' | translate }}
              </p>
              <p class="as11-warning" role="status" *ngIf="as11Status!.others_nearby?.length">
                {{ 'settings.as11.othersNearby' | translate: { machines: othersNearbyText() } }}
              </p>
              <div class="as11-different" *ngIf="as11Status!.paired_machine">
                <button type="button" class="btn btn-secondary" *ngIf="!askPairDifferent"
                        (click)="askPairDifferent = true; as11Note = ''">{{ 'settings.as11.pairDifferent' | translate }}</button>
                <div class="as11-ask" role="status" *ngIf="askPairDifferent">
                  <span>{{ 'settings.as11.pairDifferentAsk' | translate }}</span>
                  <button type="button" class="btn btn-primary" [disabled]="forgettingMachine"
                          (click)="pairDifferent()">{{ 'settings.as11.pairDifferentYes' | translate }}</button>
                  <button type="button" class="btn btn-secondary"
                          (click)="askPairDifferent = false">{{ 'settings.as11.pairDifferentNo' | translate }}</button>
                </div>
              </div>
            </ng-container>
            <p class="hint" *ngIf="as11Note" [class.as11-warning]="as11NoteErr">
              {{ as11Note }} <a routerLink="/devices" *ngIf="!as11NoteErr">{{ 'settings.devicesLink' | translate }}</a>
            </p>
            <!-- SDD-071: record each night as the machine sends it, to send us. -->
            <ng-container *ngIf="config.airsense11_ble.enabled">
              <label class="toggle-row">
                {{ 'settings.as11.capture' | translate }}
                <input type="checkbox" [(ngModel)]="config.airsense11_ble.capture" name="as11_capture" />
              </label>
              <p class="hint">{{ 'settings.as11.captureHint' | translate }}</p>
              <p class="hint" *ngIf="config.airsense11_ble.capture && captureFile?.path">
                {{ 'settings.as11.captureFile' | translate: { path: captureFile!.path, size: captureSize(captureFile!.bytes) } }}
              </p>
              <p class="hint" *ngIf="config.airsense11_ble.capture && !captureFile?.path">
                {{ 'settings.as11.captureNone' | translate }}
              </p>
              <!-- Below the recording's own line, so that line is not read as this one's. -->
              <label class="toggle-row">
                {{ 'settings.as11.liveStats' | translate }}
                <input type="checkbox" [(ngModel)]="config.airsense11_ble.live_stats" name="as11_live_stats" />
              </label>
              <p class="hint">{{ 'settings.as11.liveStatsHint' | translate }}</p>
            </ng-container>
            <!-- PR #106: how gaps in the stream are written. Shown with the
                 switch off too: a bridge's AirSense 11 stream goes through
                 the same writer. Applied live, from the next block. -->
            <label class="toggle-row">
              {{ 'settings.as11.strictGaps' | translate }}
              <input type="checkbox" [(ngModel)]="config.airsense11_ble.strict_stream_gaps" name="as11_strict_gaps" />
            </label>
            <p class="hint">{{ 'settings.as11.strictGapsHint' | translate }}</p>
          </div>
        </div>

        <!-- Section: DreamStation 2 over Bluetooth (SDD-064). Config only;
             pairing, status and the read are the Devices page's card. -->
        <div class="section" *ngIf="config.ds2_ble">
          <div class="section-header" (click)="toggle('ds2')">
            <span class="chevron" [class.open]="open['ds2']">&#9654;</span>
            {{ 'settings.ds2.heading' | translate }}
            <span class="badge" *ngIf="!config.ds2_ble.enabled">{{ 'settings.tag.optional' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['ds2']">
            <p class="section-desc">{{ 'settings.ds2.desc' | translate }}</p>
            <label class="toggle-row">
              {{ 'settings.ds2.enabled' | translate }}
              <input type="checkbox" [(ngModel)]="config.ds2_ble.enabled" name="ds2_enabled" />
            </label>
            <ng-container *ngIf="config.ds2_ble.enabled">
              <label>{{ 'settings.ds2.address' | translate }}
                <input type="text" [(ngModel)]="config.ds2_ble.address" name="ds2_address" placeholder="aa:bb:cc:dd:ee:ff" />
                <span class="hint">{{ 'settings.ds2.addressHint' | translate }}</span>
              </label>
            </ng-container>
            <!-- SDD-064 D5a: once a day at a time, or only when asked. SDD-065 D4a:
                 the same choice for a DreamStation 2 read through a Mule & Miner,
                 so it shows with this computer's Bluetooth off too. -->
            <div class="ds2-mode">
              <label class="radio-row">
                <input type="radio" name="ds2_read_mode" value="daily" [(ngModel)]="config.ds2_ble.read_mode" />
                {{ 'settings.ds2.modeDaily' | translate }}
                <input type="time" name="ds2_read_at" [(ngModel)]="config.ds2_ble.read_at"
                       [disabled]="config.ds2_ble.read_mode !== 'daily'" />
              </label>
              <label class="radio-row">
                <input type="radio" name="ds2_read_mode" value="manual" [(ngModel)]="config.ds2_ble.read_mode" />
                {{ 'settings.ds2.modeManual' | translate }}
              </label>
              <span class="hint">{{ 'settings.ds2.modeNote' | translate }}</span>
              <span class="hint">{{ 'settings.ds2.modeMule' | translate }}</span>
            </div>
            <ng-container *ngIf="config.ds2_ble.enabled">
              <p class="hint">{{ 'settings.ds2.noSleepHq' | translate }}</p>
              <p class="devices-link">
                <a routerLink="/devices">{{ 'settings.devicesLink' | translate }}</a>
              </p>
            </ng-container>
          </div>
        </div>

        <!-- Section: Löwenstein prisma over Bluetooth (SDD-085). Config only;
             pairing, status and the read are the Devices page's card. -->
        <div class="section" *ngIf="config.prisma_ble">
          <div class="section-header" (click)="toggle('prisma')">
            <span class="chevron" [class.open]="open['prisma']">&#9654;</span>
            {{ 'settings.prisma.heading' | translate }}
            <span class="badge" *ngIf="!config.prisma_ble.enabled">{{ 'settings.tag.optional' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['prisma']">
            <p class="section-desc">{{ 'settings.prisma.desc' | translate }}</p>
            <label class="toggle-row">
              {{ 'settings.prisma.enabled' | translate }}
              <input type="checkbox" [(ngModel)]="config.prisma_ble.enabled" name="prisma_enabled" />
            </label>
            <ng-container *ngIf="config.prisma_ble.enabled">
              <label>{{ 'settings.prisma.address' | translate }}
                <input type="text" [(ngModel)]="config.prisma_ble.address" name="prisma_address" placeholder="aa:bb:cc:dd:ee:ff" />
                <span class="hint">{{ 'settings.prisma.addressHint' | translate }}</span>
              </label>
              <!-- D2: the DreamStation 2's rule: once a day at a time, or only when asked. -->
              <div class="ds2-mode">
                <label class="radio-row">
                  <input type="radio" name="prisma_read_mode" value="daily" [(ngModel)]="config.prisma_ble.read_mode" />
                  {{ 'settings.ds2.modeDaily' | translate }}
                  <input type="time" name="prisma_read_at" [(ngModel)]="config.prisma_ble.read_at"
                         [disabled]="config.prisma_ble.read_mode !== 'daily'" />
                </label>
                <label class="radio-row">
                  <input type="radio" name="prisma_read_mode" value="manual" [(ngModel)]="config.prisma_ble.read_mode" />
                  {{ 'settings.ds2.modeManual' | translate }}
                </label>
                <span class="hint">{{ 'settings.prisma.modeNote' | translate }}</span>
              </div>
              <p class="hint">{{ 'settings.prisma.summaryOnly' | translate }}</p>
              <p class="devices-link">
                <a routerLink="/devices">{{ 'settings.devicesLink' | translate }}</a>
              </p>
            </ng-container>
          </div>
        </div>

        <!-- The Mule & Miner and Sleep Bridge sections moved to the Devices
             page (SDD-062 D1): they held no config, only presence and
             actions. -->

        <!-- Section: SleepHQ Sync -->
        <div class="section">
          <div class="section-header" (click)="toggle('sleephq')">
            <span class="chevron" [class.open]="open['sleephq']">&#9654;</span>
            {{ 'settings.sleephq.heading' | translate }}
            <span class="badge" *ngIf="!config.sleephq.enabled">{{ 'settings.tag.optional' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['sleephq']">
            <p class="section-desc">
              {{ 'settings.sleephq.desc' | translate }}
            </p>
            <label class="toggle-row">
              {{ 'settings.sleephq.enabled' | translate }}
              <input type="checkbox" [(ngModel)]="config.sleephq.enabled" name="sleephq_enabled" />
            </label>
            <ng-container *ngIf="config.sleephq.enabled">
              <label>
                {{ 'settings.sleephq.clientId' | translate }}
                <input type="text" [(ngModel)]="config.sleephq.client_id" name="sleephq_client_id"
                       [placeholder]="'settings.sleephq.clientIdPlaceholder' | translate" />
              </label>
              <label>
                {{ 'settings.sleephq.clientSecret' | translate }}
                <input type="password" [(ngModel)]="config.sleephq.client_secret" name="sleephq_client_secret"
                       [placeholder]="'settings.sleephq.clientSecretPlaceholder' | translate" />
              </label>
              <label class="toggle-row">
                <input type="checkbox" [(ngModel)]="config.sleephq.auto_on_session" name="sleephq_auto_session" />
                {{ 'settings.sleephq.autoSession' | translate }}
              </label>
              <label class="toggle-row">
                <input type="checkbox" [(ngModel)]="config.sleephq.auto_on_backfill" name="sleephq_auto_backfill" />
                {{ 'settings.sleephq.autoBackfill' | translate }}
              </label>
              <label>
                {{ 'settings.sleephq.quietMinutes' | translate }}
                <input type="number" [(ngModel)]="config.sleephq.quiet_minutes" name="sleephq_quiet_minutes" min="1" />
                <span class="restart-tag">{{ 'settings.tag.restart' | translate }}</span>
                <small class="hint">
                  {{ 'settings.sleephq.quietHint' | translate }}
                </small>
              </label>
            </ng-container>
          </div>
        </div>

        <!-- Section: myAir (SDD-020). Read-only, and deliberately NOT part of
             the config form: the password is exchanged for a token by a
             dedicated endpoint and is never saved, so binding it to the config
             object would be exactly the wrong shape. -->
        <div class="section">
          <div class="section-header" (click)="toggle('myair')">
            <span class="chevron" [class.open]="open['myair']">&#9654;</span>
            {{ 'settings.myair.heading' | translate }}
            <span class="badge" *ngIf="!myair.connected">{{ 'settings.tag.optional' | translate }}</span>
            <span class="badge connected" *ngIf="myair.connected">{{ 'settings.tag.connected' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['myair']">
            <p class="section-desc">
              {{ 'settings.myair.desc' | translate }}
            </p>

            <div class="myair-note">
              {{ 'settings.myair.notePre' | translate }}
              <strong>{{ 'settings.myair.noteBold' | translate }}</strong>{{ 'settings.myair.notePost' | translate }}
            </div>

            <div class="myair-state" *ngIf="myair.needs_reauth">
              {{ 'settings.myair.needsReauth' | translate }}
            </div>

            <ng-container *ngIf="!myair.connected && !myair.awaiting_code">
              <label>
                {{ 'settings.myair.email' | translate }}
                <input type="email" [(ngModel)]="myairForm.username" name="myair_username"
                       [ngModelOptions]="{standalone: true}" placeholder="you@example.com" />
              </label>
              <label>
                {{ 'settings.myair.password' | translate }}
                <input type="password" [(ngModel)]="myairForm.password" name="myair_password"
                       [ngModelOptions]="{standalone: true}"
                       [placeholder]="'settings.myair.passwordPlaceholder' | translate" />
              </label>
              <label>
                {{ 'settings.myair.region' | translate }}
                <!-- Australia is served by the North America endpoints, which is
                     not guessable and is why it is named here rather than left
                     to a user in Sydney to work out. Europe is the region with
                     an email verification step, so saying that up front stops
                     the code prompt being a surprise. -->
                <select [(ngModel)]="myairForm.region" name="myair_region"
                        [ngModelOptions]="{standalone: true}">
                  <option value="NA">{{ 'settings.myair.regionNa' | translate }}</option>
                  <option value="EU">{{ 'settings.myair.regionEu' | translate }}</option>
                </select>
              </label>
              <button type="button" class="myair-btn btn-primary" (click)="myairConnect()"
                      [disabled]="myairBusy || !myairForm.username || !myairForm.password">
                {{ (myairBusy ? 'settings.myair.signingIn' : 'settings.myair.connect') | translate }}
              </button>
            </ng-container>

            <!-- Europe emails a code the first time. After that the remembered
                 device stops it asking. -->
            <ng-container *ngIf="myair.awaiting_code">
              <label>
                {{ 'settings.myair.code' | translate }}
                <input type="text" [(ngModel)]="myairForm.code" name="myair_code"
                       [ngModelOptions]="{standalone: true}"
                       [placeholder]="'settings.myair.codePlaceholder' | translate" />
              </label>
              <button type="button" class="myair-btn btn-primary" (click)="myairVerify()"
                      [disabled]="myairBusy || !myairForm.code">
                {{ (myairBusy ? 'settings.myair.checking' : 'settings.myair.verify') | translate }}
              </button>
            </ng-container>

            <ng-container *ngIf="myair.connected">
              <div class="myair-connected">
                {{ 'settings.myair.connectedPre' | translate }} <strong>{{ myair.username }}</strong>
                {{ 'settings.myair.connectedPost' | translate:{ region: myair.region, minutes: myair.poll_minutes } }}
              </div>
              <button type="button" class="myair-btn danger" (click)="myairDisconnect()"
                      [disabled]="myairBusy">{{ 'settings.myair.disconnect' | translate }}</button>
              <small class="hint">
                {{ 'settings.myair.disconnectHint' | translate }}
              </small>
            </ng-container>

            <div class="myair-msg" *ngIf="myairMessage">{{ myairMessage }}</div>
          </div>
        </div>

        <!-- Section: CpapDash Cloud (SDD-004 mirror). Local stays authoritative. -->
        <div class="section">
          <div class="section-header" (click)="toggle('cpapdash')">
            <span class="chevron" [class.open]="open['cpapdash']">&#9654;</span>
            {{ 'settings.cloud.heading' | translate }}
            <span class="badge" *ngIf="!config.cpapdash.enabled && !config.cpapdash.stream">{{ 'settings.tag.optional' | translate }}</span>
            <span class="badge connected" *ngIf="config.cpapdash.stream && streamStatus?.state === 'connected'">{{ 'settings.tag.connected' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['cpapdash']">
            <p class="section-desc">
              {{ 'settings.cloud.desc' | translate }}
            </p>
            <!-- Checkbox first, then the label (as autoSync below), so the
                 controls line up whatever the label's length. -->
            <label class="toggle-row">
              <input type="checkbox" [(ngModel)]="config.cpapdash.enabled" name="cpapdash_enabled" />
              {{ 'settings.cloud.enabled' | translate }}
            </label>
            <ng-container *ngIf="config.cpapdash.enabled">
              <label>
                {{ 'settings.cloud.apiUrl' | translate }}
                <input type="text" [(ngModel)]="config.cpapdash.api_url" name="cpapdash_api_url"
                       placeholder="https://api.cpapdash.com" />
              </label>
            </ng-container>
            <!-- The token is shared: equipment sync and the nights both use it. Always
                 shown (SDD-105 Q4): after a disconnect both switches are off, and a
                 token pasted here is how this install links again. -->
            <label>
              {{ 'settings.cloud.token' | translate }}
              <input type="password" [(ngModel)]="config.cpapdash.token" name="cpapdash_token"
                     [placeholder]="'settings.cloud.tokenPlaceholder' | translate" />
              <small class="hint">
                {{ 'settings.cloud.tokenHint' | translate }}
              </small>
            </label>
            <!-- hms-cpap SDD-105: shown while a token is saved, whatever the switches. -->
            <div class="disconnect" *ngIf="tokenSaved" data-testid="cpapdash-disconnect">
              <small class="hint">{{ 'settings.cloud.disconnect.hint' | translate }}</small>
              <div class="disconnect-confirm" *ngIf="disconnectConfirm">
                <p>{{ 'settings.cloud.disconnect.confirm' | translate }}</p>
                <button type="button" class="btn-secondary" data-testid="disconnect-yes"
                        (click)="confirmDisconnect()">{{ 'settings.cloud.disconnect.confirmYes' | translate }}</button>
                <button type="button" class="btn-secondary" data-testid="disconnect-no"
                        (click)="cancelDisconnect()">{{ 'settings.cloud.disconnect.confirmNo' | translate }}</button>
              </div>
              <button type="button" class="btn-secondary" *ngIf="!disconnectConfirm" data-testid="disconnect-button"
                      [disabled]="disconnecting" (click)="askDisconnect()">{{ 'settings.cloud.disconnect.button' | translate }}</button>
              <p class="disconnect-working" *ngIf="disconnecting">{{ 'settings.cloud.disconnect.working' | translate }}</p>
            </div>
            <ng-container *ngIf="disconnectLine as line">
              <p class="disconnect-line" data-testid="disconnect-line" [ngSwitch]="line.kind">
                <span *ngSwitchCase="'done'">{{ 'settings.cloud.disconnect.done' | translate }}</span>
                <span *ngSwitchCase="'unreachable'">{{ 'settings.cloud.disconnect.unreachable' | translate }}</span>
                <span *ngSwitchCase="'refused'">{{ 'settings.cloud.disconnect.refused' | translate:{ status: line.status } }}</span>
                <span *ngSwitchCase="'atHome'">{{ 'settings.cloud.disconnect.atHome' | translate }}</span>
                <span *ngSwitchCase="'saveFailed'">{{ 'settings.cloud.disconnect.saveFailed' | translate }}</span>
              </p>
            </ng-container>
            <ng-container *ngIf="config.cpapdash.enabled">
              <label class="toggle-row">
                <input type="checkbox" [(ngModel)]="config.cpapdash.auto_sync" name="cpapdash_auto_sync" />
                {{ 'settings.cloud.autoSync' | translate }}
              </label>
            </ng-container>

            <!-- platform SDD-059: the nights, on their own switch. -->
            <label class="toggle-row stream-toggle">
              <input type="checkbox" [(ngModel)]="config.cpapdash.stream" name="cpapdash_stream" />
              {{ 'settings.cloud.stream' | translate }}
            </label>
            <small class="hint stream-hint">{{ 'settings.cloud.streamHint' | translate }}</small>
            <!-- The owner's leave for CpapDash support to read this install's
                 log. Off by default; nothing but this switch turns it on. -->
            <label class="toggle-row stream-toggle">
              <input type="checkbox" [(ngModel)]="config.cpapdash.support_logs" name="cpapdash_support_logs" />
              {{ 'settings.cloud.supportLogs' | translate }}
            </label>
            <small class="hint stream-hint">{{ 'settings.cloud.supportLogsHint' | translate }}</small>
            <!-- Where it stands, as saved: shown for the switch the service runs with. -->
            <div *ngIf="streamSaved && streamStatus as s" class="stream-status"
                 [class.ok]="s.state === 'connected'"
                 [class.warn]="s.state === 'connecting' || s.state === 'unreachable' || s.state === 'no_token'"
                 [class.err]="s.state === 'refused' || s.state === 'revoked' || s.state === 'closed' || s.state === 'unavailable'">
              <ng-container [ngSwitch]="s.state">
                <span *ngSwitchCase="'connected'">
                  {{ 'settings.cloud.streamState.connected' | translate:{ files: s.files_acked || 0 } }}
                  <ng-container *ngIf="s.last_ack_at">
                    {{ 'settings.cloud.streamState.lastAck' | translate:{ at: (s.last_ack_at | date:'medium') } }}
                  </ng-container>
                </span>
                <span *ngSwitchCase="'connecting'">{{ 'settings.cloud.streamState.connecting' | translate }}</span>
                <!-- Issue #98: just saved on, not started yet: an empty box said nothing. -->
                <span *ngSwitchCase="'off'">{{ 'settings.cloud.streamState.connecting' | translate }}</span>
                <span *ngSwitchCase="'no_token'">{{ 'settings.cloud.streamState.noToken' | translate }}</span>
                <span *ngSwitchCase="'unreachable'">{{ 'settings.cloud.streamState.unreachable' | translate }}</span>
                <span *ngSwitchCase="'refused'">{{ 'settings.cloud.streamState.refused' | translate:{ status: s.http_status } }}</span>
                <span *ngSwitchCase="'revoked'">{{ 'settings.cloud.streamState.revoked' | translate:{ reason: s.reason || '' } }}</span>
                <span *ngSwitchCase="'closed'">{{ 'settings.cloud.streamState.closed' | translate:{ reason: s.reason || '' } }}</span>
                <span *ngSwitchCase="'unavailable'">{{ 'settings.cloud.streamState.unavailable' | translate }}</span>
              </ng-container>
            </div>
            <!-- hms-cpap SDD-100: a paired phone reaches this install from
                 anywhere, through CpapDash's relay. Its own switch, off by default. -->
            <label class="toggle-row stream-toggle">
              <!-- platform SDD-080 D10: not offered while the relay is not
                   available; one already on can still be turned off. -->
              <input type="checkbox" [(ngModel)]="config.cpapdash.remote" name="cpapdash_remote"
                     [disabled]="!remoteAvailable && !config.cpapdash.remote"
                     data-testid="remote-switch" />
              {{ 'settings.remote.switch' | translate }}
            </label>
            <small class="hint stream-hint">{{ 'settings.remote.hint' | translate }}</small>
            <app-remote-access [saved]="remoteSaved" [refresh]="remoteRefresh"
                               [pushed]="remotePushed"
                               (available)="remoteAvailable = $event"></app-remote-access>
          </div>
        </div>

        <!-- SDD-104: the card as an ez Share serves it, to devices on the home
             network. Off by default; read on each request, so no restart. -->
        <div class="section">
          <div class="section-header" (click)="toggle('serve_cards')">
            <span class="chevron" [class.open]="open['serve_cards']">&#9654;</span>
            {{ 'settings.serveCards.heading' | translate }}
            <span class="badge" *ngIf="!config.serve_cards?.enabled">{{ 'settings.tag.optional' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['serve_cards']">
            <label class="toggle-row">
              <input type="checkbox" [(ngModel)]="config.serve_cards!.enabled" name="serve_cards_enabled"
                     data-testid="serve-cards-switch" />
              {{ 'settings.serveCards.switch' | translate }}
            </label>
            <small class="hint">{{ 'settings.serveCards.hint' | translate }}</small>
          </div>
        </div>

        <!-- Section: Sleep Stage Inference -->
        <div class="section">
          <div class="section-header" (click)="toggle('sleep_stage')">
            <span class="chevron" [class.open]="open['sleep_stage']">&#9654;</span>
            {{ 'settings.sleepStage.heading' | translate }}
            <span class="badge" *ngIf="!config.sleep_stage.enabled">{{ 'settings.tag.optional' | translate }}</span>
            <span class="restart-tag">{{ 'settings.tag.restart' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['sleep_stage']">
            <label class="toggle-row">
              {{ 'settings.sleepStage.enabled' | translate }}
              <input type="checkbox" [(ngModel)]="config.sleep_stage.enabled" name="sleep_stage_enabled" />
            </label>
            <ng-container *ngIf="config.sleep_stage.enabled">
              <label class="toggle-row">
                <input type="checkbox" [(ngModel)]="config.sleep_stage.live_inference" name="sleep_stage_live" />
                {{ 'settings.sleepStage.live' | translate }}
              </label>
              <label>
                {{ 'settings.sleepStage.modelDir' | translate }}
                <input type="text" [(ngModel)]="config.sleep_stage.model_dir" name="sleep_stage_model_dir"
                       [placeholder]="'settings.sleepStage.modelDirPlaceholder' | translate" />
              </label>
              <label>
                {{ 'settings.sleepStage.modelVersion' | translate }}
                <input type="text" [(ngModel)]="config.sleep_stage.model_version" name="sleep_stage_model_version"
                       placeholder="shhs-rf-v1" />
              </label>
            </ng-container>
          </div>
        </div>

        <!-- SDD-013: the local sleep model, shown only once a model is
             published (SDD-013 Status). Its switch acts at once through its
             own endpoint, not Save: turning it on downloads and checks the
             model. -->
        <div class="section" *ngIf="showLocalModelSection(localModel)">
          <div class="section-header" (click)="toggle('local_model'); loadLocalModel()">
            <span class="chevron" [class.open]="open['local_model']">&#9654;</span>
            {{ 'settings.localModel.heading' | translate }}
            <span class="badge" *ngIf="!localModel.enabled">{{ 'settings.tag.optional' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['local_model']">
            <p class="section-desc">{{ 'settings.localModel.desc' | translate }}</p>
            <label class="toggle-row">
              {{ 'settings.localModel.enabled' | translate }}
              <input type="checkbox" name="local_model_enabled"
                     [checked]="localModel.enabled || localModel.state === 'downloading'"
                     [disabled]="localModelBusy"
                     (change)="toggleLocalModel($any($event.target))" />
            </label>
            <div class="ml-status">
              <div class="status-row">
                <span class="status-label">{{ 'settings.status.label' | translate }}</span>
                <span class="status-value" [class.status-active]="localModel.state === 'ready'">
                  {{ ('settings.localModel.state.' + localModel.state) | translate }}
                </span>
              </div>
              <div class="status-row">
                <span class="status-label">{{ 'settings.localModel.version' | translate }}</span>
                <span class="status-value">{{ localModel.version }}</span>
              </div>
              <div class="status-row" *ngIf="localModel.last?.night">
                <span class="status-label">{{ 'settings.localModel.lastNight' | translate }}</span>
                <span class="status-value">
                  {{ localModel.last.night }} ·
                  {{ (localModel.last.how ? 'settings.localModel.how.' + localModel.last.how : 'settings.localModel.how.none') | translate }}
                </span>
              </div>
            </div>
            <p class="hint warn" *ngIf="localModelNote()">{{ localModelNote() }}</p>
            <div class="ml-actions">
              <input #modelFile type="file" accept=".gguf" hidden (change)="loadModelFile($any($event.target))" />
              <button type="button" class="btn-secondary" (click)="modelFile.click()"
                      [disabled]="localModelBusy || !localModel.published">
                {{ 'settings.localModel.loadFile' | translate }}
              </button>
              <span class="hint">{{ 'settings.localModel.loadFileHint' | translate }}</span>
            </div>
          </div>
        </div>

        <!-- Section: Agent. Needs LLM and PostgreSQL, so it is shown disabled
             with the reason rather than hidden, per SDD-012 decision 5. -->
        <div class="section">
          <div class="section-header" (click)="toggle('agent')">
            <span class="chevron" [class.open]="open['agent']">&#9654;</span>
            {{ 'settings.agent.heading' | translate }}
            <span class="badge" *ngIf="!config.agent.enabled">{{ 'settings.tag.optional' | translate }}</span>
            <span class="restart-tag">{{ 'settings.tag.restart' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['agent']">
            <p class="section-desc" *ngIf="!agentAvailable()">
              {{ 'settings.agent.unavailable' | translate }} {{ agentBlockedReason() }}
            </p>
            <label class="toggle-row">
              {{ 'settings.agent.enabled' | translate }}
              <input type="checkbox" [(ngModel)]="config.agent.enabled" name="agent_enabled"
                     [disabled]="!agentAvailable()" />
            </label>
            <ng-container *ngIf="config.agent.enabled && agentAvailable()">
              <label>
                {{ 'settings.agent.embedModel' | translate }}
                <input type="text" [(ngModel)]="config.agent.embed_model" name="agent_embed_model"
                       placeholder="nomic-embed-text" />
              </label>
              <label>
                {{ 'settings.agent.temperature' | translate }}
                <input type="number" step="0.1" min="0" max="2"
                       [(ngModel)]="config.agent.temperature" name="agent_temperature" />
              </label>
              <label>
                {{ 'settings.agent.maxIterations' | translate }}
                <input type="number" min="1" [(ngModel)]="config.agent.max_iterations" name="agent_max_iterations" />
              </label>
            </ng-container>
          </div>
        </div>

        <!-- Section: Collection Timing -->
        <div class="section">
          <div class="section-header" (click)="toggle('timing')">
            <span class="chevron" [class.open]="open['timing']">&#9654;</span>
            {{ 'settings.timing.heading' | translate }}
          </div>
          <div class="section-body" *ngIf="open['timing']">
            <label>
              {{ 'settings.timing.burstInterval' | translate }}
              <input type="number" [(ngModel)]="config.burst_interval" name="burst_interval" min="1" />
            </label>
          </div>
        </div>

        <!-- Section: Display. SDD-074 decision 2: times on the machine's clock
             (the stored text, as its screen and OSCAR show it) or on this
             computer's. Each machine's own clock is set on its Devices card. -->
        <div class="section">
          <div class="section-header" (click)="toggle('display')">
            <span class="chevron" [class.open]="open['display']">&#9654;</span>
            {{ 'settings.display.heading' | translate }}
          </div>
          <div class="section-body" *ngIf="open['display']">
            <label>
              {{ 'settings.display.showTimesOn' | translate }}
              <select [ngModel]="config.display_clock || 'machine'" (ngModelChange)="config.display_clock = $event" name="display_clock">
                <option value="machine">{{ 'settings.display.machine' | translate }}</option>
                <option value="host">{{ 'settings.display.host' | translate }}</option>
              </select>
              <small class="hint">
{{ 'settings.display.hint' | translate }}
              </small>
            </label>
            <!-- The usage target the dashboard's "Xh+ target met" and the night summary share. -->
            <label>
              {{ 'settings.display.usageTarget' | translate }}
              <input type="number" min="1" max="12" step="1" name="usage_target_hours"
                     [ngModel]="config.usage_target_hours ?? 4"
                     (ngModelChange)="config.usage_target_hours = usageTargetHoursOf($event)" />
              <small class="hint">{{ 'settings.display.usageTargetHint' | translate }}</small>
            </label>
          </div>
        </div>

        <!-- Section: Import History -->
        <div class="section" *ngIf="config.local_dir">
          <div class="section-header" (click)="toggle('backfill')">
            <span class="chevron" [class.open]="open['backfill']">&#9654;</span>
            {{ 'settings.backfill.heading' | translate }}
          </div>
          <div class="section-body" *ngIf="open['backfill']">
            <p class="section-desc">
              {{ 'settings.backfill.desc' | translate }}
            </p>
            <div class="backfill-dates">
              <label>
                {{ 'settings.backfill.startDate' | translate }}
                <input type="date" [(ngModel)]="backfillStart" name="backfill_start" />
              </label>
              <label>
                {{ 'settings.backfill.endDate' | translate }}
                <input type="date" [(ngModel)]="backfillEnd" name="backfill_end" />
              </label>
            </div>
            <span class="hint" *ngIf="backfillStart && backfillEnd">
              {{ 'settings.backfill.emptyHint' | translate }}
            </span>

            <!-- Backfill Status -->
            <div class="ml-status" *ngIf="backfillProgress">
              <div class="status-row">
                <span class="status-label">{{ 'settings.status.label' | translate }}</span>
                <!-- The state word itself comes from /api/backfill/status and is
                     the server's own vocabulary, so it stays as sent. -->
                <span class="status-value" [class.status-active]="backfillProgress.status === 'running'">
                  {{ backfillProgress.status }}
                </span>
              </div>
              <div class="status-row" *ngIf="backfillProgress.folders_total > 0">
                <span class="status-label">{{ 'settings.backfill.folders' | translate }}</span>
                <span class="status-value">{{ backfillProgress.folders_done }} / {{ backfillProgress.folders_total }}</span>
              </div>
              <div class="status-row" *ngIf="backfillProgress.sessions_saved > 0 || backfillProgress.sessions_parsed > 0">
                <span class="status-label">{{ 'settings.backfill.sessions' | translate }}</span>
                <span class="status-value">{{ 'settings.backfill.sessionsValue' | translate:{ saved: backfillProgress.sessions_saved, parsed: backfillProgress.sessions_parsed } }}</span>
              </div>
              <div class="status-row" *ngIf="backfillProgress.sessions_deleted > 0">
                <span class="status-label">{{ 'settings.backfill.replaced' | translate }}</span>
                <span class="status-value">{{ 'settings.backfill.replacedValue' | translate:{ count: backfillProgress.sessions_deleted } }}</span>
              </div>
              <div class="status-row" *ngIf="backfillProgress.errors > 0">
                <span class="status-label">{{ 'settings.backfill.errors' | translate }}</span>
                <span class="status-value" style="color: #ef5350;">{{ backfillProgress.errors }}</span>
              </div>
              <div class="status-row" *ngIf="backfillProgress.completed_at">
                <span class="status-label">{{ 'settings.backfill.completed' | translate }}</span>
                <span class="status-value">{{ backfillProgress.completed_at }}</span>
              </div>
            </div>

            <!-- Progress bar -->
            <div class="progress-bar" *ngIf="backfillRunning && backfillProgress?.folders_total > 0">
              <div class="progress-fill"
                   [style.transform]="'scaleX(' + backfillFraction() + ')'">
              </div>
            </div>

            <div class="ml-actions">
              <button type="button" class="btn-train btn-primary" (click)="startBackfill()" [disabled]="backfillRunning">
                {{ (backfillRunning ? 'settings.backfill.importing' : 'settings.backfill.start') | translate }}
              </button>
            </div>
          </div>
        </div>

        <!-- Section 2: Database -->
        <div class="section">
          <div class="section-header" (click)="toggle('database')">
            <span class="chevron" [class.open]="open['database']">&#9654;</span>
            {{ 'settings.database.heading' | translate }}
          </div>
          <div class="section-body" *ngIf="open['database']">
            <label>
              {{ 'settings.database.type' | translate }}
              <!-- Engine names are product names, not copy. -->
              <select [(ngModel)]="config.database.type" name="db_type">
                <option value="sqlite">SQLite</option>
                <option value="mysql">MySQL</option>
                <option value="postgresql">PostgreSQL</option>
              </select>
            </label>
            <label *ngIf="config.database.type === 'sqlite'">
              {{ 'settings.database.sqlitePath' | translate }}
              <input type="text" [(ngModel)]="config.database.sqlite_path" name="db_sqlite_path" placeholder="/var/lib/hms-cpap/cpap.db" />
            </label>
            <ng-container *ngIf="config.database.type !== 'sqlite'">
              <label>
                {{ 'settings.database.host' | translate }}
                <input type="text" [(ngModel)]="config.database.host" name="db_host" placeholder="localhost" />
              </label>
              <label>
                {{ 'settings.database.port' | translate }}
                <input type="number" [(ngModel)]="config.database.port" name="db_port" />
              </label>
              <label>
                {{ 'settings.database.name' | translate }}
                <input type="text" [(ngModel)]="config.database.name" name="db_name" />
              </label>
              <label>
                {{ 'settings.database.user' | translate }}
                <input type="text" [(ngModel)]="config.database.user" name="db_user" />
              </label>
              <label>
                {{ 'settings.database.password' | translate }}
                <input type="password" [(ngModel)]="config.database.password" name="db_password" />
              </label>
            </ng-container>

            <!-- Every night's daily summary, recomputed from its sessions. It
                 ran at every start until 8.2.1; it is asked for here now. -->
            <div style="display:flex;flex-direction:column;align-items:flex-start;gap:0.35rem;margin-top:1rem;padding-top:0.9rem;border-top:1px solid #2a2a3d">
              <button type="button" class="btn-secondary" (click)="recomputeDailySummary()"
                      [disabled]="recomputeState === 'asking'">
                {{ 'settings.database.recompute' | translate }}
              </button>
              <small class="hint">{{ 'settings.database.recomputeHint' | translate }}</small>
              <small class="hint" *ngIf="recomputeState === 'asked'">{{ 'settings.database.recomputeAsked' | translate }}</small>
              <small class="hint warn" *ngIf="recomputeState === 'refused'">{{ 'settings.database.recomputeRefused' | translate }}</small>
            </div>
          </div>
        </div>

        <!-- Section 3: MQTT -->
        <div class="section">
          <div class="section-header" (click)="toggle('mqtt')">
            <span class="chevron" [class.open]="open['mqtt']">&#9654;</span>
            {{ 'settings.mqtt.heading' | translate }}
            <span class="badge" *ngIf="!config.mqtt.enabled">{{ 'settings.tag.optional' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['mqtt']">
            <!-- SDD-090: while the Home Assistant integration owns a machine,
                 MQTT is its connection: the fields stay as saved, locked. -->
            <app-ha-owner-notice context="settings" (ownedChange)="haOwned = $event"></app-ha-owner-notice>
            <fieldset class="oscar-fields" [disabled]="haOwned">
            <label class="toggle-row">
              {{ 'settings.mqtt.enabled' | translate }}
              <input type="checkbox" [(ngModel)]="config.mqtt.enabled" name="mqtt_enabled" />
            </label>
            <ng-container *ngIf="config.mqtt.enabled">
              <label>
                {{ 'settings.mqtt.broker' | translate }}
                <input type="text" [(ngModel)]="config.mqtt.broker" name="mqtt_broker" placeholder="127.0.0.1" />
              </label>
              <label>
                {{ 'settings.mqtt.port' | translate }}
                <input type="number" [(ngModel)]="config.mqtt.port" name="mqtt_port" />
              </label>
              <label>
                {{ 'settings.mqtt.username' | translate }}
                <input type="text" [(ngModel)]="config.mqtt.username" name="mqtt_username" />
              </label>
              <label>
                {{ 'settings.mqtt.password' | translate }}
                <input type="password" [(ngModel)]="config.mqtt.password" name="mqtt_password" />
              </label>
              <label>
                {{ 'settings.mqtt.clientId' | translate }}
                <input type="text" [(ngModel)]="config.mqtt.client_id" name="mqtt_client_id"
                       placeholder="hms_cpap" />
                <small class="hint">
                  {{ 'settings.mqtt.clientIdHint' | translate }}
                </small>
              </label>
            </ng-container>
            </fieldset>
          </div>
        </div>

        <!-- Section 4: LLM Summaries -->
        <div class="section">
          <div class="section-header" (click)="toggle('llm')">
            <span class="chevron" [class.open]="open['llm']">&#9654;</span>
            {{ 'settings.llm.heading' | translate }}
            <span class="badge" *ngIf="!config.llm.enabled">{{ 'settings.tag.optional' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['llm']">
            <label class="toggle-row">
              {{ 'settings.llm.enabled' | translate }}
              <input type="checkbox" [(ngModel)]="config.llm.enabled" name="llm_enabled" />
            </label>
            <ng-container *ngIf="config.llm.enabled">
              <label>
                {{ 'settings.llm.provider' | translate }}
                <!-- Gemini and Anthropic are bare vendor names; the other two
                     carry a descriptor that does need translating. -->
                <select [(ngModel)]="config.llm.provider" name="llm_provider">
                  <option value="ollama">{{ 'settings.llm.providerOllama' | translate }}</option>
                  <option value="openai">{{ 'settings.llm.providerOpenai' | translate }}</option>
                  <option value="gemini">Gemini</option>
                  <option value="anthropic">Anthropic</option>
                </select>
                <span class="hint" *ngIf="config.llm.provider === 'openai'">
                  {{ 'settings.llm.openaiHint' | translate }}
                </span>
              </label>
              <label>
                {{ 'settings.llm.endpoint' | translate }}
                <input type="text" [(ngModel)]="config.llm.endpoint" name="llm_endpoint"
                       [placeholder]="'settings.llm.endpointPlaceholder' | translate" />
              </label>
              <label>
                {{ 'settings.llm.model' | translate }}
                <input type="text" [(ngModel)]="config.llm.model" name="llm_model" placeholder="llama3.1:8b" />
              </label>
              <label>
                {{ 'settings.llm.apiKey' | translate }}
                <input type="password" [(ngModel)]="config.llm.api_key" name="llm_api_key"
                       [placeholder]="'settings.llm.apiKeyPlaceholder' | translate" />
              </label>
              <label>
                {{ 'settings.llm.maxTokens' | translate }}
                <input type="number" [(ngModel)]="config.llm.max_tokens" name="llm_max_tokens" min="1" />
                <span class="restart-tag">{{ 'settings.tag.restart' | translate }}</span>
              </label>
              <label>
                {{ 'settings.llm.promptFile' | translate }}
                <input type="text" [(ngModel)]="config.llm.prompt_file" name="llm_prompt_file"
                       [placeholder]="'settings.llm.promptFilePlaceholder' | translate" />
                <span class="restart-tag">{{ 'settings.tag.restart' | translate }}</span>
              </label>
            </ng-container>
          </div>
        </div>

        <!-- Section 5: ML Training -->
        <div class="section">
          <div class="section-header" (click)="toggle('ml_training')">
            <span class="chevron" [class.open]="open['ml_training']">&#9654;</span>
            {{ 'settings.ml.heading' | translate }}
            <span class="badge" *ngIf="!config.ml_training.enabled">{{ 'settings.tag.optional' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['ml_training']">
            <label class="toggle-row">
              {{ 'settings.ml.enabled' | translate }}
              <input type="checkbox" [(ngModel)]="config.ml_training.enabled" name="ml_enabled" />
            </label>
            <ng-container *ngIf="config.ml_training.enabled">
              <label>
                {{ 'settings.ml.schedule' | translate }}
                <select [(ngModel)]="config.ml_training.schedule" name="ml_schedule">
                  <option value="daily">{{ 'settings.ml.daily' | translate }}</option>
                  <option value="weekly">{{ 'settings.ml.weekly' | translate }}</option>
                  <option value="monthly">{{ 'settings.ml.monthly' | translate }}</option>
                </select>
              </label>
              <label>
                {{ 'settings.ml.minDays' | translate }}
                <input type="number" [(ngModel)]="config.ml_training.min_days" name="ml_min_days" min="7" />
              </label>
              <label>
                {{ 'settings.ml.maxLookback' | translate }}
                <input type="number" [(ngModel)]="config.ml_training.max_training_days" name="ml_max_days" min="0"
                       [placeholder]="'settings.ml.maxLookbackPlaceholder' | translate" />
                <span class="hint">{{ 'settings.ml.maxLookbackHint' | translate }}</span>
              </label>
              <label>
                {{ 'settings.ml.modelDir' | translate }}
                <input type="text" [(ngModel)]="config.ml_training.model_dir" name="ml_model_dir"
                       placeholder="~/.hms-cpap/models" />
              </label>

              <!-- ML Status -->
              <div class="ml-status" *ngIf="mlStatus">
                <div class="status-row">
                  <span class="status-label">{{ 'settings.status.label' | translate }}</span>
                  <!-- Server's own state word, same as the backfill status above. -->
                  <span class="status-value" [class.status-active]="mlStatus.status === 'training'">
                    {{ mlStatus.status }}<!-- Issue #215: the days it has of the days it needs. --><ng-container *ngIf="mlStatus.waiting"> ({{ mlStatus.days_available }} / {{ mlStatus.min_days }})</ng-container>
                  </span>
                </div>
                <div class="status-row">
                  <span class="status-label">{{ 'settings.ml.lastTrained' | translate }}</span>
                  <span class="status-value">{{ mlStatus.last_trained || ('settings.status.never' | translate) }}</span>
                </div>
                <div class="status-row" *ngIf="mlStatus.models_loaded">
                  <span class="status-label">{{ 'settings.ml.models' | translate }}</span>
                  <span class="status-value">{{ 'settings.ml.modelsLoaded' | translate:{ count: mlStatus.model_count } }}</span>
                </div>
                <div class="model-metrics" *ngIf="mlStatus.models?.length">
                  <div class="metric-row" *ngFor="let m of mlStatus.models">
                    <span class="metric-name">{{ m.name }}</span>
                    <span class="metric-val">{{ m.primary_metric | number:'1.4-4' }}</span>
                  </div>
                </div>
              </div>

              <div class="ml-actions">
                <button type="button" class="btn-train btn-primary" (click)="trainNow()" [disabled]="mlTraining">
                  {{ (mlTraining ? 'settings.ml.training' : 'settings.ml.train') | translate }}
                </button>
              </div>
            </ng-container>
          </div>
        </div>

        <!-- Section 6: LLM Prompt -->
        <div class="section">
          <div class="section-header" (click)="toggle('llm_prompt')">
            <span class="chevron" [class.open]="open['llm_prompt']">&#9654;</span>
            {{ 'settings.prompt.heading' | translate }}
          </div>
          <div class="section-body" *ngIf="open['llm_prompt']">
            <label>
              {{ 'settings.prompt.text' | translate }}
              <textarea [(ngModel)]="llmPrompt" name="llm_prompt_text" rows="10"
                        [placeholder]="'common.loading' | translate"></textarea>
            </label>
            <div class="prompt-path" *ngIf="llmPromptPath">{{ 'settings.prompt.file' | translate:{ path: llmPromptPath } }}</div>
            <div class="prompt-actions">
              <button type="button" class="btn-save-prompt btn-primary" (click)="saveLlmPrompt()" [disabled]="savingPrompt">
                {{ (savingPrompt ? 'settings.prompt.saving' : 'settings.prompt.save') | translate }}
              </button>
              <button type="button" class="btn-reset btn-secondary" (click)="resetLlmPrompt()">{{ 'settings.prompt.reset' | translate }}</button>
            </div>
          </div>
        </div>

        <!-- SDD-041: the detail behind the dashboard's update banner. Not part
             of save(): nothing here is written to config.json. -->
        <div class="section">
          <div class="section-header" (click)="toggle('updates')">
            <span class="chevron" [class.open]="open['updates']">&#9654;</span>
            {{ 'settings.updates.heading' | translate }}
            <span class="badge" *ngIf="update?.available">{{ 'settings.updates.newBadge' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['updates']">
            <p class="section-desc" *ngIf="update?.containerised">
              {{ 'settings.updates.containerised' | translate }}
            </p>
            <ng-container *ngIf="update && !update.containerised">
              <p class="section-desc">
                {{ 'settings.updates.running' | translate:{ current: update.current } }}
                <ng-container *ngIf="update.latest">
                  &middot; {{ 'settings.updates.latest' | translate:{ latest: update.latest } }}
                </ng-container>
              </p>
              <p class="section-desc" *ngIf="update.checked && !update.available && !update.error">
                {{ 'settings.updates.current' | translate }}
              </p>
              <p class="section-desc" *ngIf="update.available">
                {{ 'settings.updates.available' | translate:{ latest: update.latest } }}
                <a *ngIf="update.release_url" [href]="update.release_url" target="_blank" rel="noopener">
                  {{ 'settings.updates.releasePage' | translate }}</a>
              </p>
              <pre class="update-notes" *ngIf="update.available && update.notes">{{ update.notes }}</pre>
              <p class="hint" *ngIf="update.error">
                {{ 'settings.updates.lastError' | translate:{ error: update.error } }}
              </p>
              <p class="hint" *ngIf="update.checked_at">
                {{ 'settings.updates.checkedAt' | translate:{ when: (update.checked_at | date:'medium') } }}
              </p>

              <!-- The last install attempt, as its helper reported it. -->
              <p class="section-desc" *ngIf="update.last_result?.present && update.last_result.ok">
                {{ 'settings.updates.lastOk' | translate:{ version: update.last_result.version,
                   when: (update.last_result.at | date:'medium') } }}
              </p>
              <p class="hint warn" *ngIf="update.last_result?.present && !update.last_result.ok">
                {{ 'settings.updates.lastFailed' | translate:{ version: update.last_result.version,
                   step: update.last_result.step, message: update.last_result.message } }}
              </p>

              <!-- D6: who owns a rollback of the data. -->
              <p class="hint" *ngIf="update.can_apply">
                {{ (update.database === 'sqlite' ? 'settings.updates.backupSqlite'
                                                 : 'settings.updates.backupServer')
                   | translate:{ database: update.database } }}
              </p>
              <p class="hint" *ngIf="update.available && !update.installer">
                {{ 'settings.updates.manual' | translate }}
              </p>

              <p class="section-desc" *ngIf="updateFlow.phase !== 'idle'">
                <ng-container [ngSwitch]="updateFlow.phase">
                  <span *ngSwitchCase="'applying'">{{ ('updateBanner.step.' + (updateFlow.step || 'downloading')) | translate:{ latest: update.latest } }}</span>
                  <span *ngSwitchCase="'restarting'">{{ 'updateBanner.restarting' | translate:{ latest: update.latest } }}</span>
                  <span *ngSwitchCase="'busy'">{{ 'updateBanner.busy' | translate }}</span>
                  <span *ngSwitchCase="'failed'">{{ 'updateBanner.failed' | translate:{ error: updateFlow.error } }}</span>
                </ng-container>
              </p>

              <div class="update-actions">
                <button type="button" class="btn-train btn-primary" (click)="checkForUpdate()"
                        [disabled]="updateChecking || updateFlow.phase === 'applying' || updateFlow.phase === 'restarting'">
                  {{ (updateChecking ? 'settings.updates.checking' : 'settings.updates.checkNow') | translate }}
                </button>
                <button type="button" class="btn-train btn-primary" *ngIf="update.can_apply && updateFlow.phase === 'idle'"
                        (click)="updateFlow.apply(update)">
                  {{ 'settings.updates.apply' | translate:{ latest: update.latest } }}
                </button>
                <button type="button" class="btn-train btn-primary" *ngIf="updateFlow.phase === 'busy'"
                        (click)="updateFlow.apply(update, true)">
                  {{ 'updateBanner.applyNow' | translate }}
                </button>
              </div>

              <!-- D1 opt-in. Saved with the form; off by default. -->
              <label class="toggle-row" *ngIf="update.installer">
                <input type="checkbox" [(ngModel)]="config.auto_update" name="auto_update" />
                {{ 'settings.updates.auto' | translate }}
              </label>
              <p class="hint" *ngIf="update.installer">{{ 'settings.updates.autoHint' | translate }}</p>
            </ng-container>
          </div>
        </div>

        <!-- Section 7: Device -->
        <div class="section">
          <div class="section-header" (click)="toggle('device')">
            <span class="chevron" [class.open]="open['device']">&#9654;</span>
            {{ 'settings.device.heading' | translate }}
            <span class="restart-tag">{{ 'settings.tag.restart' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['device']">
            <label>
              {{ 'settings.device.id' | translate }}
              <input type="text" [(ngModel)]="config.device_id" name="device_id" placeholder="23243570851" />
            </label>
            <label>
              {{ 'settings.device.name' | translate }}
              <input type="text" [(ngModel)]="config.device_name" name="device_name" placeholder="ResMed AirSense 11" />
            </label>
          </div>
        </div>

        <!-- Section: Advanced. Both of these are resolved once at startup and
             both can make the app unreachable, so they sit last and warn. -->
        <div class="section">
          <div class="section-header" (click)="toggle('advanced')">
            <span class="chevron" [class.open]="open['advanced']">&#9654;</span>
            {{ 'settings.advanced.heading' | translate }}
            <span class="restart-tag">{{ 'settings.tag.restart' | translate }}</span>
          </div>
          <div class="section-body" *ngIf="open['advanced']">
            <label>
              {{ 'settings.advanced.webPort' | translate }}
              <input type="number" [(ngModel)]="config.web_port" name="web_port" min="1" max="65535" />
              <small class="hint warn">
                {{ 'settings.advanced.webPortHint' | translate }}
              </small>
            </label>
            <label>
              {{ 'settings.advanced.staticDir' | translate }}
              <input type="text" [(ngModel)]="config.static_dir" name="static_dir"
                     (focus)="confirmStaticDir()" [readonly]="!staticDirUnlocked" />
              <small class="hint warn" *ngIf="!staticDirUnlocked">
                {{ 'settings.advanced.staticLocked' | translate }}
              </small>
              <small class="hint" *ngIf="staticDirUnlocked">
                {{ 'settings.advanced.staticHint' | translate }}
              </small>
            </label>
          </div>
        </div>

        <div class="actions">
          <button type="submit" class="btn-save btn-primary" [disabled]="saving">
            {{ (saving ? 'settings.actions.saving' : 'settings.actions.save') | translate }}
          </button>
        </div>
      </form>

      <!-- SDD-012: saved is not the same as in effect. Everything absent from
           BurstCollectorService's ConfigSnapshot only lands on a restart, and
           until now the page said "saved" and left it at that. -->
      <div class="restart-banner" *ngIf="restartPending">
        <div class="restart-text">
          <strong>{{ 'settings.restart.banner' | translate }}</strong>
          {{ restartReason }}
          <span *ngIf="portMoved"> {{ 'settings.restart.portMove' | translate:{ port: config?.web_port } }}</span>
        </div>
        <div class="restart-actions">
          <button type="button" class="btn-save btn-primary" (click)="restartNow()" [disabled]="restarting">
            {{ (restarting ? 'settings.restart.restarting' : 'settings.restart.now') | translate }}
          </button>
          <button type="button" class="btn-link" (click)="dismissRestart()" [disabled]="restarting">
            {{ 'settings.restart.later' | translate }}
          </button>
        </div>
      </div>
      <div class="restart-banner manual" *ngIf="restartManual">
        <div class="restart-text">
          <strong>{{ 'settings.restart.manual' | translate }}</strong>
          {{ 'settings.restart.manualBody' | translate }}
        </div>
      </div>

      <!-- Toast -->
      <div class="toast" *ngIf="toast" [class.toast-error]="toastError">{{ toast }}</div>
    </div>
  `,
  styleUrls: ['./settings-as11.css', './settings-disconnect.css'],
  styles: [`
    .settings { padding: 1.5rem; max-width: 720px; }
    h2 { color: #e0e0e0; margin-bottom: 1.25rem; }

    .loading { color: #aaa; }
    .error { color: #ef5350; margin-bottom: 1rem; }

    .section {
      background: #1e1e2f; border: 1px solid #333; border-radius: 8px;
      margin-bottom: 0.75rem; overflow: hidden;
    }
    .section-header {
      display: flex; align-items: center; gap: 0.5rem;
      padding: 0.85rem 1rem; cursor: pointer;
      color: #e0e0e0; font-weight: 600; font-size: 0.95rem;
      user-select: none; transition: background 0.15s;
    }
    .section-header:hover { background: rgba(255,255,255,0.04); }

    .chevron {
      display: inline-block; font-size: 0.7rem; transition: transform 0.2s;
      color: #64b5f6;
    }
    .chevron.open { transform: rotate(90deg); }

    .badge {
      margin-left: auto; font-size: 0.7rem; font-weight: 400;
      color: #888; text-transform: uppercase; letter-spacing: 0.05em;
    }

    /* SDD-012: marks a field that only takes effect after a restart. */
    .restart-tag {
      margin-left: 0.5rem; font-size: 0.62rem; font-weight: 600;
      color: #ffb74d; text-transform: uppercase; letter-spacing: 0.06em;
      border: 1px solid #ffb74d55; border-radius: 3px; padding: 0.05rem 0.3rem;
      white-space: nowrap;
    }
    /* SDD-020 myAir */
    .source-note { display: block; margin-top: 0.5rem; line-height: 1.5; }
    /* SDD-080 D7: the OSCAR fields */
    .oscar-block { border: 1px solid #333; border-radius: 6px; padding: 0.75rem 0.9rem; margin: 0.75rem 0; }
    .oscar-block > b { display: block; margin-bottom: 0.25rem; }
    .oscar-block > .hint { display: block; margin-bottom: 0.5rem; line-height: 1.45; }
    .oscar-block label .hint { display: block; margin-top: 0.25rem; }
    .oscar-block .hint.ok { color: #4ade80; font-style: normal; }
    .oscar-actions { display: flex; align-items: center; gap: 0.75rem; flex-wrap: wrap; margin-top: 0.5rem; }
    /* SDD-081 D9 */
    .oscar-where, .oscar-helper-line { display: flex; gap: 1rem; flex-wrap: wrap; align-items: center; margin: .4rem 0; }
    .oscar-where label { flex-direction: row; align-items: center; gap: .4rem; }
    .oscar-steps { margin: .25rem 0 .5rem 1.1rem; padding: 0; line-height: 1.6; }
    .oscar-block .ok { color: #4ade80; font-style: normal; }
    .oscar-fields { border: 0; padding: 0; margin: 0; }
    .oscar-fields:disabled { opacity: .55; }
    .oscar-actions .btn-primary { padding: 0.45rem 1rem; border-radius: 6px; font-weight: 600; cursor: pointer; font-size: 0.8rem; }
    .badge.connected { background: #14532d; color: #4ade80; }
    .myair-note { background: rgba(100, 181, 246, 0.08); border: 1px solid rgba(100, 181, 246, 0.35);
                  border-radius: 6px; padding: 0.6rem 0.8rem; color: #cfe6fb; font-size: 0.8rem;
                  line-height: 1.5; margin-bottom: 0.75rem; }
    .myair-state { background: rgba(251, 191, 36, 0.08); border: 1px solid rgba(251, 191, 36, 0.4);
                   border-radius: 6px; padding: 0.6rem 0.8rem; color: #fde68a; font-size: 0.8rem;
                   margin-bottom: 0.75rem; }
    .myair-connected { color: #ddd; font-size: 0.85rem; margin-bottom: 0.6rem; }
    .myair-msg { color: #9ad0a0; font-size: 0.8rem; margin-top: 0.6rem; }
    .myair-btn { padding: 0.45rem 1rem; border-radius: 6px; font-weight: 600; cursor: pointer; font-size: 0.8rem; }
    .myair-btn:disabled { opacity: 0.5; cursor: not-allowed; }
    .myair-msg.err { color: #f87171; }
    .hint.inline { display: inline; margin-left: 0.5rem; }
    .myair-btn.danger { background: transparent; border: 1px solid #f87171; color: #f87171; }    /* platform SDD-059: the nights' switch and where it stands. */
    .stream-toggle { margin-top: 1rem; }
    .stream-hint { display: block; margin: -0.25rem 0 0.6rem; line-height: 1.5; }
    .stream-status { border-radius: 6px; padding: 0.55rem 0.8rem; font-size: 0.8rem;
                     line-height: 1.5; border: 1px solid #444; color: #ccc; }
    .stream-status.ok { background: rgba(74, 222, 128, 0.08); border-color: rgba(74, 222, 128, 0.4);
                        color: #bbf7d0; }
    .stream-status.warn { background: rgba(251, 191, 36, 0.08); border-color: rgba(251, 191, 36, 0.4);
                          color: #fde68a; }
    .stream-status.err { background: rgba(248, 113, 113, 0.08); border-color: rgba(248, 113, 113, 0.45);
                         color: #fecaca; }
    /* SDD-062 D1: a section whose device has a card points there. */
    .devices-link { font-size: 0.82rem; margin: 0.2rem 0 0.6rem; }
    .bridges { border: 1px solid #333; border-radius: 8px; padding: .6rem .8rem; margin: 0 0 .9rem; }
    .bridges b { color: #e0e0e0; }
    .link-btn { background: none; border: none; color: #64b5f6; cursor: pointer; }
    .devices-link a { color: #64b5f6; }

    .section-header .restart-tag { margin-left: auto; }
    .section-header .badge + .restart-tag { margin-left: 0.5rem; }

    .restart-banner {
      display: flex; align-items: center; gap: 1rem; flex-wrap: wrap;
      margin-top: 1rem; padding: 0.85rem 1rem; border-radius: 6px;
      background: #2a2416; border: 1px solid #ffb74d55; color: #f0e6d2;
      font-size: 0.85rem;
    }
    .restart-banner.manual { background: #2a1c16; border-color: #ff8a6555; }
    .restart-text { flex: 1; min-width: 260px; line-height: 1.45; }
    .restart-actions { display: flex; align-items: center; gap: 0.5rem; }
    .btn-link {
      background: none; border: none; color: var(--btn-blue-text); cursor: pointer;
      font-size: 0.8rem; text-decoration: underline; padding: 0.4rem;
    }
    .btn-link:disabled { opacity: 0.5; cursor: default; }
    .hint.warn { color: #ffb74d; font-style: normal; }

    /* A field the current mode cannot work without. */
    .required-tag {
      margin-left: 0.5rem; font-size: 0.62rem; font-weight: 600;
      color: #ff8a65; text-transform: uppercase; letter-spacing: 0.06em;
      border: 1px solid #ff8a6555; border-radius: 3px; padding: 0.05rem 0.3rem;
    }
    /* A plain label is a flex COLUMN, so a bare tag span stretches to the full
       width and reads as a banner rather than a marker. Both tags opt out. */
    label > .required-tag,
    label > .restart-tag { align-self: flex-start; margin-left: 0; }
    input.field-missing {
      border-color: #ff8a65 !important;
      background: #2a1c16 !important;
    }

    .section-body { padding: 0 1rem 1rem; }

    label {
      display: flex; flex-direction: column; gap: 0.3rem;
      color: #bbb; font-size: 0.85rem; margin-top: 0.75rem;
    }
    .transport-row { display: flex; align-items: center; gap: 0.5rem; }
    .transport-row select { flex: 1; min-width: 0; }
    .transport-img { flex: none; width: 48px; height: 48px; object-fit: contain; margin: -0.5rem 0; }
    label.toggle-row {
      flex-direction: row; align-items: center; gap: 0.6rem;
    }
    label.toggle-row input[type="checkbox"] {
      width: 18px; height: 18px; accent-color: #64b5f6; cursor: pointer;
    }
    /* SDD-064 D5a: the DreamStation's read, a radio pair. */
    .ds2-mode { display: flex; flex-direction: column; margin-top: 0.5rem; }
    label.radio-row { flex-direction: row; align-items: center; gap: 0.6rem; margin-top: 0.5rem; }
    label.radio-row input[type="radio"] { accent-color: #64b5f6; cursor: pointer; }
    label.radio-row input[type="time"] { color-scheme: dark; padding: 0.3rem 0.5rem; }
    .ds2-mode .hint { margin-top: 0.5rem; }

    input, select {
      background: #15152a; border: 1px solid #444; border-radius: 4px;
      color: #e0e0e0; padding: 0.5rem 0.6rem; font-size: 0.9rem;
      outline: none; transition: border-color 0.2s;
    }
    input:focus, select:focus { border-color: #64b5f6; }
    select { cursor: pointer; }
    input[type="number"] { max-width: 160px; }

    .actions { margin-top: 1.25rem; display: flex; }
    /* Button colours: styles.scss (.btn-primary, .btn-secondary); sizes here. */
    .btn-save { padding: 0.6rem 2rem; font-size: 0.95rem; }

    .toast {
      position: fixed; bottom: 1.5rem; right: 1.5rem;
      background: #2e7d32; color: #fff; padding: 0.75rem 1.25rem;
      border-radius: 6px; font-size: 0.9rem; z-index: 1000;
      animation: fadeIn 0.2s;
    }
    .toast-error { background: #c62828; }
    @keyframes fadeIn { from { opacity: 0; transform: translateY(8px); } to { opacity: 1; transform: translateY(0); } }

    /* ML Training */
    .ml-status { margin-top: 1rem; }
    .status-row {
      display: flex; justify-content: space-between; padding: 0.3rem 0;
      font-size: 0.85rem; border-bottom: 1px solid #2a2a3d;
    }
    .status-label { color: #888; }
    .status-value { color: #e0e0e0; }
    .status-active { color: #66bb6a; font-weight: 600; }
    .model-metrics { margin-top: 0.5rem; }
    .metric-row {
      display: flex; justify-content: space-between; padding: 0.2rem 0;
      font-size: 0.8rem; color: #aaa;
    }
    .metric-name { color: #90caf9; }
    .metric-val { font-family: monospace; }
    .ml-actions { margin-top: 0.75rem; }
    .btn-train { padding: 0.5rem 1.5rem; font-size: 0.9rem; }

    /* The standard secondary button (setup's): dashboard blue outline. */
    .btn-secondary {
      background: transparent; color: #64b5f6; border: 1px solid #64b5f6;
      border-radius: 6px; padding: 0.5rem 1rem; font-size: 0.9rem;
      cursor: pointer; transition: all 0.2s;
    }
    .btn-secondary:hover:not(:disabled) { background: rgba(100, 181, 246, 0.1); }
    .btn-secondary:disabled { opacity: 0.5; cursor: not-allowed; }
    .ml-actions .hint { display: block; margin-top: 0.4rem; }

    /* LLM Prompt */
    textarea {
      background: #15152a; border: 1px solid #444; border-radius: 4px;
      color: #e0e0e0; padding: 0.5rem 0.6rem; font-size: 0.85rem;
      font-family: monospace; width: 100%; resize: vertical;
      outline: none; transition: border-color 0.2s;
    }
    textarea:focus { border-color: #64b5f6; }
    .prompt-path { font-size: 0.75rem; color: #666; margin-top: 0.3rem; }
    .prompt-actions { margin-top: 0.75rem; display: flex; gap: 0.75rem; }
    .btn-save-prompt { padding: 0.5rem 1.5rem; font-size: 0.9rem; }
    .btn-reset { padding: 0.5rem 1rem; font-size: 0.85rem; }
    .hint { font-size: 0.7rem; color: #666; font-style: italic; }

    /* Backfill / Import History */
    .section-desc {
      color: #999; font-size: 0.85rem; margin: 0.5rem 0 0.75rem;
      line-height: 1.4;
    }
    .backfill-dates {
      display: grid; grid-template-columns: 1fr 1fr; gap: 0.75rem;
    }
    .progress-bar {
      margin-top: 0.75rem; height: 6px; background: #2a2a3d;
      border-radius: 3px; overflow: hidden;
    }
    /* Scaled rather than resized: animating width relayouts the bar on every
       poll tick, and transform stays on the compositor. The origin has to be
       explicit or the fill grows from its centre in both directions. */
    .progress-fill {
      width: 100%; height: 100%; background: #64b5f6; border-radius: 3px;
      transform-origin: left center;
      transition: transform 0.3s ease;
    }
    .update-actions { display: flex; gap: 0.5rem; flex-wrap: wrap; margin: 0.25rem 0 0.75rem; }
    .update-notes {
      white-space: pre-wrap; font-family: inherit; color: #bbb; font-size: 0.8rem; background: #16161f;
      border: 1px solid #333; border-radius: 6px; padding: 0.6rem 0.75rem;
      max-height: 14rem; overflow: auto; margin: 0 0 0.75rem;
    }
  `]
})
export class SettingsComponent implements OnInit, OnDestroy {
  config: AppConfig | null = null;
  /** A source's picture (public/sources/), null for a folder. */
  readonly sourceImage = (kind: string | undefined): string | null => sourceImage(kind ?? '');
  loading = true;
  saving = false;
  error = '';
  toast = '';
  toastError = false;

  // ML Training state
  mlStatus: any = null;
  mlTraining = false;

  // SDD-013: the local sleep model, as GET /api/local-model/status says.
  // Read when the page opens, when the section is opened and after each
  // action: on those events, never on a timer. Null: an older server.
  localModel: any = null;
  localModelBusy = false;
  localModelError = '';
  readonly showLocalModelSection = showLocalModelSection;
  readonly usageTargetHoursOf = usageTargetHoursOf;

  // Backfill state
  backfillStart = '';
  backfillEnd = '';
  backfillRunning = false;
  /** Database, "Recompute every night's summary": idle, asking, asked or refused. */
  recomputeState: 'idle' | 'asking' | 'asked' | 'refused' = 'idle';
  backfillProgress: any = null;

  private destroy$ = new Subject<void>();
  private readonly live = inject(LiveService);   // SDD-092

  // SDD-020 myAir. Held apart from `config` on purpose: the password is
  // exchanged for a token by its own endpoint and is never saved, so binding it
  // into the config form would invite it to be written to disk.
  myair: any = { available: false, enabled: false, connected: false };
  myairForm = { username: '', password: '', region: 'NA', code: '' };
  myairBusy = false;
  myairMessage = '';

  // platform SDD-059: where "Send my nights to CpapDash" stands. Read when the
  // page opens, when the section is opened and after a save: on those events,
  // never on a timer.
  streamStatus: CpapDashStreamStatus | null = null;

  /** The switch as saved, which is the one the service runs with. */
  get streamSaved(): boolean { return !!this.pristine?.cpapdash?.stream; }

  // hms-cpap SDD-100: the remote card reads again after a save, and follows
  // the watch socket's "remote" frames in between.
  remoteRefresh = 0;
  remotePushed: RemoteStatus | null = null;
  /** platform SDD-080 D10: the card's answer; true until it has one. */
  remoteAvailable = true;
  get remoteSaved(): boolean { return !!this.pristine?.cpapdash?.remote; }

  // hms-cpap SDD-105: "Disconnect from CpapDash". The button shows while a token is
  // saved, whatever the switches; a press asks inline first.
  disconnectConfirm = false;
  disconnecting = false;
  disconnectLine: DisconnectLine | null = null;
  get tokenSaved(): boolean { return cpapdashTokenSaved(this.pristine); }

  loadStreamStatus(): void {
    this.api.getCpapDashStreamStatus().subscribe({
      next: (s) => { this.streamStatus = s; },
      error: () => { this.streamStatus = null; },
    });
  }

  // SDD-071: the AirSense 11 capture file, read on the same events as the
  // stream state (page open, section opened, after a save), never on a timer.
  captureFile: { enabled: boolean; path: string; bytes: number } | null = null;

  loadCaptureStatus(): void {
    this.api.getAs11BleStatus().subscribe({
      next: (s) => { this.captureFile = s.capture ?? null; this.as11Status = s; },
      error: () => { this.captureFile = null; this.as11Status = null; },
    });
  }

  // #108: the paired machine and the other ResMed machines seen nearby, from
  // the same status read (page open, section opened, after a save).
  as11Status: As11BleStatus | null = null;
  askPairDifferent = false;
  forgettingMachine = false;
  as11Note = '';
  as11NoteErr = false;

  /** "ResMed 123418 (does not know this pairing), ResMed 777001". */
  othersNearbyText(): string {
    const refused = this.t.instant('settings.as11.otherRefused');
    return (this.as11Status?.others_nearby ?? [])
      .map((o) => (o.refused ? `${o.name} (${refused})` : o.name))
      .join(', ');
  }

  /** #108: the pairing and the saved machine removed; the new one is paired on the Devices page. */
  pairDifferent(): void {
    if (this.forgettingMachine) return;
    this.forgettingMachine = true;
    this.api.as11ForgetMachine().subscribe({
      next: () => {
        this.forgettingMachine = false;
        this.askPairDifferent = false;
        this.as11Note = this.t.instant('settings.as11.pairDifferentDone');
        this.as11NoteErr = false;
        this.loadCaptureStatus();
      },
      error: (e) => {
        this.forgettingMachine = false;
        this.askPairDifferent = false;
        this.as11Note = this.t.instant('settings.as11.pairDifferentFailed', { error: e?.error?.error ?? e?.message ?? '' });
        this.as11NoteErr = true;
      },
    });
  }

  /** "12.3 MB": the capture file's size, read the way a person reads it. */
  captureSize(bytes: number): string {
    if (bytes < 1024 * 1024) return `${Math.max(1, Math.round(bytes / 1024))} KB`;
    return `${(bytes / (1024 * 1024)).toFixed(1)} MB`;
  }

  // BLE adapter status
  bleStatus = '';

  // SDD-041: the last update check, and whether "check now" is in flight.
  update: UpdateStatus | null = null;
  updateChecking = false;

  // LLM Prompt state
  llmPrompt = '';
  llmPromptPath = '';
  savingPrompt = false;
  defaultPrompt = '';

  // ── SDD-020 myAir ────────────────────────────────────────────────────────
  //
  // Deliberately not part of save(): the password goes to /api/myair/connect,
  // which exchanges it for a token and discards it. It is cleared from the form
  // the moment the request is sent, so it does not linger in the page either.

  // ── SDD-041 updates ──────────────────────────────────────────────────────

  loadUpdateStatus(): void {
    this.api.getUpdateStatus().subscribe({
      next: (s) => { this.update = s; },
      error: () => { this.update = null; },
    });
  }

  checkForUpdate(): void {
    this.updateChecking = true;
    this.api.checkForUpdate().subscribe({
      next: (s) => { this.update = s; this.updateChecking = false; },
      error: () => { this.updateChecking = false; },
    });
  }

  loadMyAirStatus(): void {
    this.api.getMyAirStatus().subscribe({
      next: (s) => {
        this.myair = s || { available: false, connected: false };
        if (this.myair.username && !this.myairForm.username) {
          this.myairForm.username = this.myair.username;
        }
        if (this.myair.region) this.myairForm.region = this.myair.region;
      },
      error: () => { this.myair = { available: false, connected: false }; },
    });
  }

  myairConnect(): void {
    this.myairBusy = true;
    this.myairMessage = '';
    const password = this.myairForm.password;
    this.myairForm.password = '';  // out of the page as soon as it is sent

    this.api.myairConnect(this.myairForm.username, password, this.myairForm.region)
      .subscribe({
        next: (r: any) => {
          this.myairBusy = false;
          this.myairMessage = r?.message || '';
          this.loadMyAirStatus();
        },
        error: (e) => {
          this.myairBusy = false;
          this.myairMessage = e?.error?.error || this.t.instant('settings.myair.errConnect');
        },
      });
  }

  myairVerify(): void {
    this.myairBusy = true;
    this.myairMessage = '';
    const code = this.myairForm.code;
    this.myairForm.code = '';

    this.api.myairVerify(code).subscribe({
      next: (r: any) => {
        this.myairBusy = false;
        this.myairMessage = r?.message || '';
        this.loadMyAirStatus();
      },
      error: (e) => {
        this.myairBusy = false;
        this.myairMessage = e?.error?.error || this.t.instant('settings.myair.errVerify');
      },
    });
  }

  myairDisconnect(): void {
    this.myairBusy = true;
    this.myairMessage = '';
    this.api.myairDisconnect().subscribe({
      next: (r: any) => {
        this.myairBusy = false;
        this.myairMessage = r?.message || '';
        this.myairForm.password = '';
        this.loadMyAirStatus();
      },
      error: () => {
        this.myairBusy = false;
        this.myairMessage = this.t.instant('settings.myair.errDisconnect');
      },
    });
  }

  /** SDD-090: the Home Assistant integration owns a machine; MQTT fields locked. */
  haOwned = false;

  open: Record<string, boolean> = {
    source: true,
    logging: false,
    o2ring: false,
    oximetry_files: false,
    garmin: false,
    as11: false,
    sleephq: false,
    myair: false,
    cpapdash: false,
    sleep_stage: false,
    local_model: false,
    agent: false,
    timing: false,
    backfill: false,
    database: true,
    mqtt: false,
    llm: false,
    ml_training: false,
    llm_prompt: false,
    updates: false,
    device: true,
    advanced: false,
  };

  // SDD-012 restart state.
  //
  // `pristine` is the config as the server last confirmed it. Restart-required
  // changes are detected by diffing against it AFTER a successful save, so the
  // banner reflects what the server actually accepted rather than what is
  // currently typed into the form.
  private pristine: AppConfig | null = null;
  restartPending = false;
  restartManual = false;
  restarting = false;
  restartReason = '';
  portMoved = false;
  staticDirUnlocked = false;

  /**
   * Settings absent from BurstCollectorService::ConfigSnapshot, which is the
   * entire hot-reload surface. Anything listed here reaches the config file and
   * the in-memory config but never the running service until it restarts.
   *
   * `database` is listed despite reloadConfig() rebuilding db_service_, because
   * main.cpp hands the original IDatabase to five consumers and only the burst
   * collector's copy is swapped. A partial swap is not something to advertise
   * as working.
   *
   * The second element is a translation key, not a label: the reason sentence
   * is assembled at render time so a language can name its own settings.
   */
  private static readonly RESTART_KEYS: ReadonlyArray<[string, string]> = [
    ['web_port', 'settings.restart.key.webPort'],
    ['static_dir', 'settings.restart.key.staticDir'],
    ['ezshare_range', 'settings.restart.key.ezshareRange'],
    ['llm.max_tokens', 'settings.restart.key.llmMaxTokens'],
    ['llm.prompt_file', 'settings.restart.key.llmPromptFile'],
    ['mqtt.client_id', 'settings.restart.key.mqttClientId'],
    ['sleephq', 'settings.restart.key.sleephq'],
    ['agent', 'settings.restart.key.agent'],
    ['sleep_stage', 'settings.restart.key.sleepStage'],
    ['logging', 'settings.restart.key.logging'],
    ['database', 'settings.restart.key.database'],
    // SDD-042: the id every night is stored and read under. A live switch moved
    // the collector alone and left the pages reading the old one (ticket 129).
    ['device_id', 'settings.restart.key.deviceId'],
    // main.cpp builds the ML training service once, at start, from these: switched on
    // in Settings it is not running until then, and Train answers not_configured.
    ['ml_training', 'settings.restart.key.mlTraining'],
  ];

  // ── SDD-073 D10: the Sleep Bridges, in Source ─────────────────────────────
  bridges: SleepBridge[] = [];
  bridgesWatchClosed = false;

  // SDD-080 D7: the OSCAR fields, saved and checked on their own.
  oscar: { program: string; data_dir: string; profile: string } | null = null;
  oscarFound = '';
  oscarCheck: any = null;
  oscarProfiles: string[] = [];
  oscarContainerised = false;
  oscarSaving = false;
  /** SDD-081 D9: OSCAR on this computer, or on a home PC (the helper). Shown
   *  from what is there: the helper once one is remembered or in a container,
   *  else this computer. Choosing only changes what the page shows. */
  oscarWhere: 'here' | 'helper' = 'here';
  oscarHelper: { remembered: boolean; name: string; connected: boolean; update?: boolean } | null = null;
  oscarStreamPort = 8894;
  get hostAddress(): string { return window.location.hostname; }

  loadOscar(): void {
    this.api.getOscar().subscribe({
      next: (v) => {
        this.oscarFound = v?.found_program || '';
        this.oscarContainerised = !!v?.containerised;
        this.oscarHelper = v?.helper ?? null;
        this.oscarStreamPort = v?.stream_port ?? 8894;
        this.oscarWhere = this.oscarHelper?.remembered || this.oscarContainerised ? 'helper' : 'here';
        this.oscarCheck = v?.check || null;
        this.oscarProfiles = (v?.check?.profiles ?? []) as string[];
        // The program found where this OS's installer puts it fills an empty field.
        this.oscar = {
          program: v?.program || this.oscarFound,
          data_dir: v?.data_dir || '',
          profile: v?.profile || 'hms-cpap',
        };
      },
      error: () => { this.oscar = null; },   // an older server: no section
    });
  }

  // SDD-103: where ring recordings are saved as files, and the one press that
  // writes the ones already stored. Read on page open, never on a timer.
  oximetryFiles: { enabled: boolean; folder: string } | null = null;
  oximetryWriting = false;
  oximetryWritten: number | null = null;
  oximetryError = false;

  loadOximetryFiles(): void {
    this.api.getOximetryFiles().subscribe({
      next: (v) => { this.oximetryFiles = v; },
      error: () => { this.oximetryFiles = null; },
    });
  }

  writeOximetryPast(): void {
    this.oximetryWriting = true;
    this.oximetryError = false;
    this.oximetryWritten = null;
    this.api.writeOximetryPast().subscribe({
      next: (r) => { this.oximetryWriting = false; this.oximetryWritten = r.written; },
      error: () => { this.oximetryWriting = false; this.oximetryError = true; },
    });
  }

  saveOscar(): void {
    if (!this.oscar) return;
    this.oscarSaving = true;
    this.api.saveOscar(this.oscar).subscribe({
      next: (v) => {
        this.oscarSaving = false;
        this.oscarCheck = v?.check || null;
        this.oscarProfiles = (v?.check?.profiles ?? []) as string[];
      },
      error: () => { this.oscarSaving = false; },
    });
  }
  private bridgeWatch: SleepBridgeWatch;

  /** In use: the SAVED source is a local folder at this bridge's folder. */
  bridgeInUse(cardRoot: string | undefined): boolean {
    return bridgeInUse(this.pristine as any, cardRoot);
  }

  trackBridge(_: number, b: SleepBridge): string { return b.sender; }

  /** The list, then every bridge event the server pushes on the watch socket. */
  watchBridges(): void {
    this.bridgesWatchClosed = false;
    this.bridgeWatch.connect();
  }

  constructor(private api: CpapApiService, private t: TranslateService,
              public updateFlow: UpdateFlowService, zone: NgZone) {
    this.bridgeWatch = new SleepBridgeWatch(zone, (f) => {
      if (f.t === 'sleepbridge' && f.status) this.bridges = (f.status.bridges ?? []) as SleepBridge[];
      // Issue #98: the stream's state as it changes (a Save starts it
      // "off" -> "connecting" -> "connected"), not only as it was read.
      const stream = streamOfFrame<CpapDashStreamStatus>(f);
      if (stream) this.streamStatus = stream;
      // SDD-100: a phone asking to pair, the relay's state, a channel.
      const remote = remoteOfFrame<RemoteStatus>(f);
      if (remote) this.remotePushed = remote;
      // The model loaded from a file (or downloaded) is in place, or refused.
      const model = localModelOfFrame(f);
      if (model) {
        this.localModel = model;
        if (model.state === 'error' && typeof model['message'] === 'string') this.localModelError = model['message'] as string;
      }
    }, () => { this.bridgesWatchClosed = true; });
  }

  ngOnDestroy(): void {
    this.bridgeWatch.close();
    this.destroy$.next();
    this.destroy$.complete();
  }

  ngOnInit(): void {
    this.api.getSleepBridges().subscribe({
      next: (s) => { this.bridges = s?.bridges ?? []; },
      error: () => {},
    });
    this.watchBridges();
    this.loadMyAirStatus();
    this.loadUpdateStatus();
    this.loadStreamStatus();
    this.loadLocalModel();
    this.loadOscar();
    this.loadOximetryFiles();
    // hms-cpap SDD-105 step 7 (SDD-092): another open Settings tab saved, or a
    // disconnect was made. A page with no unsaved edits reads the config again;
    // a page with edits keeps them, and its own Save sends them.
    this.live.changes('settings').pipe(takeUntil(this.destroy$)).subscribe(() => {
      if (this.config && JSON.stringify(this.config) === JSON.stringify(this.pristine)) this.reloadConfig();
    });

    this.api.getConfig().subscribe({
      next: (cfg) => {
        this.applyDefaults(cfg);
        this.config = cfg;
        this.pristine = JSON.parse(JSON.stringify(cfg));
        this.loading = false;
        // Load ML status if enabled
        if (cfg.ml_training?.enabled) this.loadMlStatus();
        // Auto-detect backfill date range if local_dir is set
        if (cfg.local_dir) this.scanBackfillDates();
        // Check BLE adapter if BLE mode
        if (cfg.o2ring?.mode === 'ble') this.checkBleAdapter();
      },
      error: (err) => {
        this.error = this.t.instant('settings.loadError');
        this.loading = false;
      },
    });

    // Load LLM prompt
    this.api.getLlmPrompt().subscribe({
      next: (res) => {
        this.llmPrompt = res.prompt;
        this.llmPromptPath = res.path;
        this.defaultPrompt = res.prompt;
      },
      error: () => {},
    });
  }

  /** Fills in the blocks an older server does not send, so the template's bindings always resolve. */
  private applyDefaults(cfg: AppConfig): void {
    // Ensure ml_training exists with defaults
    if (!cfg.ml_training) {
      cfg.ml_training = { enabled: false, schedule: 'weekly', model_dir: '', min_days: 30, max_training_days: 0 };
    }
    if (!cfg.o2ring) {
      cfg.o2ring = { enabled: false, mode: 'http', mule_url: '' };
    }
    if (cfg.o2ring.set_clock === undefined) cfg.o2ring.set_clock = true;
    if (!cfg.airsense11_ble) {
      cfg.airsense11_ble = { enabled: false, address: '', capture: false, live_stats: false, strict_stream_gaps: false };
    }
    if (cfg.airsense11_ble.capture === undefined) cfg.airsense11_ble.capture = false;
    if (cfg.airsense11_ble.live_stats === undefined) cfg.airsense11_ble.live_stats = false;
    if (cfg.airsense11_ble.strict_stream_gaps === undefined) cfg.airsense11_ble.strict_stream_gaps = false;
    if (!cfg.ds2_ble) {
      cfg.ds2_ble = { enabled: false, address: '' };
    }
    if (cfg.ds2_ble.read_mode !== 'manual') cfg.ds2_ble.read_mode = 'daily';
    if (!cfg.ds2_ble.read_at) cfg.ds2_ble.read_at = '11:00';
    if (!cfg.prisma_ble) {
      cfg.prisma_ble = { enabled: false, address: '' };
    }
    if (cfg.prisma_ble.read_mode !== 'manual') cfg.prisma_ble.read_mode = 'daily';
    if (!cfg.prisma_ble.read_at) cfg.prisma_ble.read_at = '11:00';
    if (!cfg.sleephq) {
      cfg.sleephq = { enabled: false, client_id: '', client_secret: '',
                      auto_on_session: true, auto_on_backfill: true,
                      quiet_minutes: 15 };
    }
    if (cfg.sleephq.quiet_minutes == null) cfg.sleephq.quiet_minutes = 15;
    // SDD-001: a config.json from before the setting reads as the parser's default.
    if (cfg.desat_drop_pct == null) cfg.desat_drop_pct = 3;
    // SDD-012: an older config.json predates these blocks entirely, and an
    // absent block would otherwise blow up the template's [(ngModel)] paths.
    if (!cfg.agent) {
      cfg.agent = { enabled: false, embed_model: 'nomic-embed-text',
                    temperature: 0.3, max_iterations: 5 };
    }
    if (!cfg.sleep_stage) {
      cfg.sleep_stage = { enabled: false, live_inference: true,
                          model_dir: '', model_version: 'shhs-rf-v1' };
    }
    if (!cfg.logging) {
      cfg.logging = { enabled: true, file: '', max_mb: 5, keep: 3 };
    }
    if (!cfg.cpapdash) {
      cfg.cpapdash = { enabled: false, api_url: 'https://api.cpapdash.com',
                       token: '', auto_sync: false, stream: false };
    }
    if (cfg.cpapdash.stream == null) cfg.cpapdash.stream = false;
    if (cfg.cpapdash.support_logs == null) cfg.cpapdash.support_logs = false;
    // SDD-104: an older server has no card switch; it is off.
    if (!cfg.serve_cards) cfg.serve_cards = { enabled: false };
    // SDD-103: an older server has no switch for ring files; the default is on.
    if (!cfg.download_oximetry) cfg.download_oximetry = { enabled: true };
    // SDD-078: an older server has no Garmin block; then there is no section.
    if (cfg.garmin && cfg.garmin.email == null) cfg.garmin.email = '';
    if (cfg.archive_dir == null) cfg.archive_dir = '';
    if (cfg.static_dir == null) cfg.static_dir = '';
  }

  /**
   * Reads the config again as the server holds it now: after a disconnect, and
   * when another open tab saved. Nothing here starts a scan or a check; the
   * page's first load does those.
   */
  reloadConfig(): void {
    this.api.getConfig().subscribe({
      next: (cfg) => {
        this.applyDefaults(cfg);
        this.config = cfg;
        this.pristine = JSON.parse(JSON.stringify(cfg));
        this.loadStreamStatus();
        this.remoteRefresh++;
      },
      error: () => {},
    });
  }

  // hms-cpap SDD-105: "Disconnect from CpapDash". The line stays until the page is left.
  askDisconnect(): void {
    this.disconnectLine = null;
    this.disconnectConfirm = true;
  }

  cancelDisconnect(): void {
    this.disconnectConfirm = false;
  }

  confirmDisconnect(): void {
    if (this.disconnecting) return;
    this.disconnectConfirm = false;
    this.disconnecting = true;
    this.disconnectLine = null;
    this.api.disconnectCpapDash().subscribe({
      next: () => this.disconnectAnswered(200, null),
      error: (e) => this.disconnectAnswered(e?.status ?? 0, e?.error),
    });
  }

  private disconnectAnswered(status: number, body: any): void {
    this.disconnecting = false;
    const out = disconnectOutcome(status, body);
    this.disconnectLine = out.line;
    if (out.reloadConfig) this.reloadConfig();
  }

  toggle(section: string): void {
    this.open[section] = !this.open[section];
    if (section === 'cpapdash' && this.open[section]) this.loadStreamStatus();
    if (section === 'as11' && this.open[section]) this.loadCaptureStatus();
  }

  save(): void {
    if (!this.config || this.saving) return;
    this.saving = true;
    const submitted: AppConfig = JSON.parse(JSON.stringify(this.config));
    this.api.updateConfig(withoutAs11Machine(this.config)).subscribe({
      next: () => {
        this.saving = false;
        this.showToast(this.t.instant('settings.actions.saved'), false);
        this.evaluateRestart(submitted);
        this.pristine = submitted;
        this.loadStreamStatus();   // the switch and the token reach the service on save
        this.remoteRefresh++;      // SDD-100: and the remote switch
        this.loadCaptureStatus();
      },
      error: () => {
        this.saving = false;
        this.showToast(this.t.instant('settings.actions.saveFailed'), true);
      },
    });
  }

  /** Read a dotted path off a config object, for the RESTART_KEYS comparison. */
  private valueAt(cfg: any, path: string): any {
    return path.split('.').reduce((o, k) => (o == null ? o : o[k]), cfg);
  }

  /**
   * Decide whether the save that just succeeded needs a restart, and say which
   * settings caused it. Compared against `pristine` so an untouched field never
   * triggers the banner just because the user opened its section.
   */
  private evaluateRestart(saved: AppConfig): void {
    if (!this.pristine) return;
    const changed: string[] = [];
    for (const [path, label] of SettingsComponent.RESTART_KEYS) {
      const before = JSON.stringify(this.valueAt(this.pristine, path) ?? null);
      const after = JSON.stringify(this.valueAt(saved, path) ?? null);
      if (before !== after) changed.push(label);
    }
    this.portMoved = this.valueAt(this.pristine, 'web_port') !== this.valueAt(saved, 'web_port');
    if (!changed.length) return;

    const labels = changed.map((k) => this.t.instant(k));
    const list = labels.length === 1
      ? labels[0]
      : labels.slice(0, -1).join(', ') + ' ' + this.t.instant('settings.restart.and') +
        ' ' + labels[labels.length - 1];
    this.restartReason = this.t.instant('settings.restart.reason', { list });
    this.restartPending = true;
    this.restartManual = false;
  }

  dismissRestart(): void {
    this.restartPending = false;
  }

  /**
   * SDD-012: POST /api/config/restart, then wait for the process to answer again.
   *
   * When the web port changed, the old origin is already dead, so /health is
   * polled on the NEW port and the page moves itself there. Otherwise the
   * current origin is polled and the page simply reloads.
   */
  restartNow(): void {
    if (!this.config || this.restarting) return;
    this.restarting = true;
    const target = this.portMoved
      ? `${window.location.protocol}//${window.location.hostname}:${this.config.web_port}`
      : '';
    this.api.restartService().subscribe({
      next: (res: any) => {
        if (res && res.restarting === false) {
          // Cannot restart itself. Say so rather than spinning on a process
          // that is never going to go away.
          this.restarting = false;
          this.restartPending = false;
          this.restartManual = true;
          return;
        }
        this.pollUntilBack(target, 1);
      },
      error: () => {
        this.restarting = false;
        this.showToast(this.t.instant('settings.restart.requestFailed'), true);
      },
    });
  }

  /** Poll /health until the restarted process answers, then land the user back. */
  private pollUntilBack(origin: string, attempt: number): void {
    // ~20s, matching the wizard's window and far beyond a normal restart.
    if (attempt > 40) {
      this.restarting = false;
      this.showToast(
        origin
          ? this.t.instant('settings.restart.noAnswer', { origin })
          : this.t.instant('settings.restart.noComeback'),
        true);
      return;
    }
    const url = (origin || '') + '/health';
    fetch(url, { cache: 'no-store' })
      .then((r) => {
        if (!r.ok) throw new Error('not ready');
        if (origin) window.location.href = origin + '/settings';
        else window.location.reload();
      })
      .catch(() => setTimeout(() => this.pollUntilBack(origin, attempt + 1), 500));
  }

  /** SDD-012 decision 3: static_dir is editable, but not by accident. */
  confirmStaticDir(): void {
    if (this.staticDirUnlocked) return;
    this.staticDirUnlocked = window.confirm(this.t.instant('settings.advanced.confirm'));
  }

  /**
   * Does the selected source download files that have to be written somewhere?
   *
   * Mirrors PreflightService::sourceNeedsArchive. local and lowenstein read
   * files already on disk; ezShare and FlashAir receive them over the network.
   */
  sourceNeedsArchive(): boolean {
    // The transport, which the picker above edits; the legacy `source` only
    // catches up on save. SDD-031: a Sefam card behind an ez Share is copied
    // into this folder, so it needs one exactly as a ResMed card does.
    const t = this.config?.transport ?? this.config?.source;
    return t === 'ezshare' || t === 'flashair';
  }

  /** SDD-031: an ez Share reads ResMed or Sefam; any other format goes back to
   *  ResMed. SDD-056: a FlashAir reads ResMed, and a Luna or a Sefam card the
   *  way an ez Share does. */
  onTransportChange(transport: string): void {
    if (!this.config) return;
    // SDD-060: a Luna (bmc) runs an ez Share too, and so does a Philips card.
    if (transport === 'ezshare' &&
        !['resmed', 'sefam', 'bmc', 'philips'].includes(this.config.format)) {
      this.config.format = 'resmed';
    }
    if (transport === 'flashair' && !['resmed', 'sefam', 'bmc'].includes(this.config.format)) {
      this.config.format = 'resmed';
    }
  }

  /** Required by the current source, and empty. Ticket 67's silent failure. */
  archiveDirMissing(): boolean {
    return this.sourceNeedsArchive() && !this.config?.archive_dir?.trim();
  }

  /** The agent needs LLM and PostgreSQL; shown disabled with the reason. */
  agentAvailable(): boolean {
    return !!this.config?.llm?.enabled && this.config?.database?.type === 'postgresql';
  }

  agentBlockedReason(): string {
    if (!this.config) return '';
    const missing: string[] = [];
    if (!this.config.llm?.enabled) missing.push(this.t.instant('settings.agent.blockedLlm'));
    if (this.config.database?.type !== 'postgresql') missing.push(this.t.instant('settings.agent.blockedDb'));
    if (!missing.length) return '';
    const list = missing.join(` ${this.t.instant('settings.restart.and')} `);
    return this.t.instant('settings.agent.blocked', { list });
  }

  // ── SDD-013: the local sleep model ──────────────────────────────────────

  loadLocalModel(): void {
    this.api.getLocalModelStatus().subscribe({
      next: (s) => this.localModel = s,
      error: () => {},   // an older server: no section
    });
  }

  /** The line under the status: no model published yet is said in the page's
   *  language; anything else is the server's own reason. */
  localModelNote(): string {
    const s = this.localModel;
    if (!s) return '';
    if (s.state === 'not_published') return this.t.instant('settings.localModel.notPublished');
    // The state line already says it, in the page's language.
    if (s.state === 'no_runtime') return this.localModelError;
    return this.localModelError || s.message || '';
  }

  toggleLocalModel(box: HTMLInputElement): void {
    const on = box.checked;
    this.localModelBusy = true;
    this.localModelError = '';
    (on ? this.api.enableLocalModel() : this.api.disableLocalModel()).subscribe({
      next: (s) => { this.localModel = s; this.localModelBusy = false; },
      error: (err) => {
        box.checked = !on;
        this.localModelBusy = false;
        if (this.localModel?.state !== 'not_published')
          this.localModelError = err?.error?.error || this.t.instant('settings.localModel.failed');
        this.loadLocalModel();
      },
    });
  }

  loadModelFile(input: HTMLInputElement): void {
    const file = input.files?.[0];
    input.value = '';
    if (!file) return;
    this.localModelBusy = true;
    this.localModelError = '';
    this.api.loadLocalModelFile(file).subscribe({
      next: (s) => { this.localModel = s; this.localModelBusy = false; },
      error: (err) => {
        this.localModelBusy = false;
        this.localModelError = err?.error?.error || this.t.instant('settings.localModel.failed');
        this.loadLocalModel();
      },
    });
  }

  loadMlStatus(): void {
    this.api.getMlStatus().subscribe({
      next: (status) => this.mlStatus = status,
      error: () => {},
    });
  }

  trainNow(): void {
    this.mlTraining = true;
    this.api.triggerMlTraining().subscribe({
      next: () => {
        this.showToast(this.t.instant('settings.ml.started'), false);
        // Poll status every 5s for up to 2 minutes using switchMap to prevent overlapping requests
        let polls = 0;
        timer(0, 5000).pipe(
          takeUntil(this.destroy$),
          switchMap(() => this.api.getMlStatus()),
          tap((status) => {
            this.mlStatus = status;
            polls++;
          }),
          takeWhile((status) => status?.status === 'training' && polls <= 24),
        ).subscribe({
          complete: () => {
            this.mlTraining = false;
            if (this.mlStatus?.status !== 'training') {
              this.showToast(this.t.instant('settings.ml.complete'), false);
            }
          },
        });
      },
      error: () => {
        this.mlTraining = false;
        this.showToast(this.t.instant('settings.ml.failed'), true);
      },
    });
  }

  scanBackfillDates(): void {
    this.api.scanBackfillDates().subscribe({
      next: (res) => {
        if (res.start_date) this.backfillStart = res.start_date;
        if (res.end_date) this.backfillEnd = res.end_date;
      },
      error: () => {},
    });
    // Also load any existing backfill progress
    this.api.getBackfillStatus().subscribe({
      next: (status) => {
        if (status.status !== 'idle' && status.status !== 'not_available') {
          this.backfillProgress = status;
          if (status.status === 'running') {
            this.backfillRunning = true;
            this.pollBackfillStatus();
          }
        }
      },
      error: () => {},
    });
  }

  /**
   * Progress as a 0..1 scale factor for the bar's transform.
   *
   * Guards its own divisor rather than leaning on the template's *ngIf: a
   * scaleX(NaN) silently renders nothing, which would read as "no progress"
   * instead of as the bug it is.
   */
  backfillFraction(): number {
    const total = this.backfillProgress?.folders_total ?? 0;
    if (total <= 0) return 0;
    const done = this.backfillProgress?.folders_done ?? 0;
    return Math.min(1, Math.max(0, done / total));
  }

  recomputeDailySummary(): void {
    this.recomputeState = 'asking';
    this.api.recomputeDailySummary().subscribe({
      next: r => { this.recomputeState = r?.accepted ? 'asked' : 'refused'; },
      error: () => { this.recomputeState = 'refused'; },
    });
  }

  startBackfill(): void {
    this.backfillRunning = true;
    this.backfillProgress = null;
    const start = this.backfillStart || undefined;
    const end = this.backfillEnd || undefined;
    this.api.triggerBackfill(start, end).subscribe({
      next: () => {
        this.showToast(this.t.instant('settings.backfill.started'), false);
        this.pollBackfillStatus();
      },
      error: () => {
        this.backfillRunning = false;
        this.showToast(this.t.instant('settings.backfill.startFailed'), true);
      },
    });
  }

  private pollBackfillStatus(): void {
    // SDD-092: read once now, then again each time the server says the
    // backfill moved (an `upload` step or a stored night); no clock.
    merge(of(null), this.live.changes('upload', 'night')).pipe(
      takeUntil(this.destroy$),
      switchMap(() => this.api.getBackfillStatus()),
      tap((status) => {
        this.backfillProgress = status;
      }),
      takeWhile((status) => status.status === 'running'),
    ).subscribe({
      complete: () => {
        this.backfillRunning = false;
        const status = this.backfillProgress;
        if (status?.status === 'complete') {
          this.showToast(
            this.t.instant('settings.backfill.complete', { count: status.sessions_saved }), false);
        } else if (status?.status === 'error') {
          this.showToast(this.t.instant('settings.backfill.failed', {
            error: status.error_message || this.t.instant('settings.backfill.unknownError'),
          }), true);
        }
      },
    });
  }

  saveLlmPrompt(): void {
    this.savingPrompt = true;
    this.api.updateLlmPrompt(this.llmPrompt).subscribe({
      next: () => {
        this.savingPrompt = false;
        this.showToast(this.t.instant('settings.prompt.saved'), false);
      },
      error: () => {
        this.savingPrompt = false;
        this.showToast(this.t.instant('settings.prompt.saveFailed'), true);
      },
    });
  }

  resetLlmPrompt(): void {
    this.llmPrompt = this.defaultPrompt;
  }

  checkBleAdapter(): void {
    this.bleStatus = 'checking';
    this.api.testBle().subscribe({
      next: (res) => {
        if (!res.compiled) this.bleStatus = 'not_compiled';
        else if (res.status === 'adapter_found') this.bleStatus = 'ok';
        else if (res.status === 'radio_off') this.bleStatus = 'radio_off';
        else if (res.status === 'unauthorized') this.bleStatus = 'unauthorized';
        else if (res.status === 'bluez_error') this.bleStatus = 'error';
        else this.bleStatus = 'no_adapter';
      },
      error: () => this.bleStatus = 'error',
    });
  }

  private showToast(msg: string, isError: boolean): void {
    this.toast = msg;
    this.toastError = isError;
    setTimeout(() => (this.toast = ''), 3000);
  }
}
