varying mediump vec2 uv0;
uniform sampler2D texture0;

#if (defined(USE_VERTEX_COLOR) || defined(USE_CURVE_CORRECTION))
varying lowp vec4 vtxColor;
#endif

#ifdef USE_CURVE_CORRECTION
uniform sampler2D correctionMap;
uniform int inPalette;
#endif

void main()
{
	lowp vec4 color = jetAlphaTexture2D(texture0, uv0);
		
#ifdef USE_CURVE_CORRECTION
	// aprox 30% of the red value, 59% of the green value, and 11% of the blue value
	// this converts from RGB to luminance. 
	// inPalette pixelLine selected on gradient map.
	// 0.00390625 conversion from 0->255 to 0.0->1.0. Change it if gradient map size is changed.
	highp vec2 texCoords = vec2( color.r * 0.295 + color.g * 0.585 + color.b * 0.105 , float(inPalette) * 0.00390625 + 0.002);
	color = vec4( texture2D(correctionMap, texCoords).rgb, vtxColor.a * color.a );
#endif

#ifdef USE_INACTIVE	
	lowp vec3 grayColor = vec3(dot(color.rgb, vec3(0.295, 0.585, 0.105)));
	grayColor = mix(grayColor, vec3(0.22, 0.38, 0.44), 1.0 - grayColor.r * grayColor.g * grayColor.b);
	color = vec4(grayColor.rgb, color.a);
#endif //

#ifdef USE_VERTEX_COLOR
	color = vtxColor * color;
#endif

	gl_FragColor = color;
}
