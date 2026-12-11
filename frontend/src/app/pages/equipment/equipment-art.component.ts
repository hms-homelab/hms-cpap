import { Component, Input, OnChanges } from '@angular/core';
import { CommonModule } from '@angular/common';
import { DomSanitizer, SafeHtml } from '@angular/platform-browser';
import { equipmentIcon, equipmentPicture } from './equipment-art';

/**
 * A piece of equipment's small picture, as the CpapDash app shows it: the
 * model's own when there is one, else a line icon for its kind. The icons
 * are this file's constant SVG, never user text, so trusting them is safe.
 */
@Component({
  selector: 'app-equipment-art',
  standalone: true,
  imports: [CommonModule],
  template: `
    <span class="art" [style.width.px]="size" [style.height.px]="size" [class.tile]="!picture">
      <img *ngIf="picture; else icon" [src]="picture" alt="" [width]="size" [height]="size" loading="lazy" />
      <ng-template #icon><span class="ic" [innerHTML]="svg"></span></ng-template>
    </span>
  `,
  styles: [`
    :host { display: inline-flex; flex-shrink: 0; }
    .art { display: inline-flex; align-items: center; justify-content: center; border-radius: 8px; overflow: hidden; }
    /* The renders leave room around the product: zoomed in, it fills the square. */
    .art img { width: 100%; height: 100%; object-fit: cover; display: block; transform: scale(1.4); }
    .tile { background: rgba(100, 181, 246, 0.1); color: #64b5f6; }
    .ic { display: inline-flex; width: 62%; height: 62%; }
    .ic ::ng-deep svg { width: 100%; height: 100%; }
  `],
})
export class EquipmentArtComponent implements OnChanges {
  @Input() typeKey = '';
  @Input() variant: string | null | undefined = '';
  @Input() brand: string | null | undefined = '';
  @Input() model: string | null | undefined = '';
  @Input() size = 44;

  picture: string | null = null;
  svg: SafeHtml = '';

  constructor(private sanitizer: DomSanitizer) {}

  ngOnChanges(): void {
    this.picture = equipmentPicture(this.brand, this.model);
    const body = equipmentIcon(this.typeKey, this.variant);
    this.svg = this.sanitizer.bypassSecurityTrustHtml(
      `<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round">${body}</svg>`);
  }
}
