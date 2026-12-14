import { expect, test } from 'vitest';

import { hsvStringToColor } from '../src/light.mjs';

test('hsvStringToColor parses every component as base 10', () => {
    expect(hsvStringToColor('50,100,100')).toStrictEqual({h: 50, s: 100, v: 100});
    expect(hsvStringToColor('360,0,7')).toStrictEqual({h: 360, s: 0, v: 7});
});

test('hsvStringToColor falls back to zero for missing components', () => {
    expect(hsvStringToColor('10,20')).toStrictEqual({h: 10, s: 20, v: 0});
});
