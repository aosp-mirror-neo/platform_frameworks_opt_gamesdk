/*
 * Copyright (C) 2021 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
package com.google.androidgamesdk;

import static android.view.inputmethod.EditorInfo.IME_ACTION_DONE;
import static android.view.inputmethod.EditorInfo.IME_FLAG_NO_FULLSCREEN;

import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.content.res.AssetManager;
import android.content.res.Configuration;
import android.graphics.PixelFormat;
import android.os.Build;
import android.os.Build.VERSION;
import android.os.Build.VERSION_CODES;
import android.os.Bundle;
import android.os.Looper;
import android.os.SystemClock;
import android.text.InputType;
import android.util.Log;
import android.view.InputDevice;
import android.view.KeyCharacterMap;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewTreeObserver.OnGlobalLayoutListener;
import android.view.WindowManager;
import android.view.inputmethod.EditorInfo;
import android.widget.FrameLayout;
import android.window.OnBackInvokedDispatcher;
import androidx.annotation.Keep;
import androidx.appcompat.app.AppCompatActivity;
import androidx.core.graphics.Insets;
import androidx.core.view.DisplayCutoutCompat;
import androidx.core.view.OnApplyWindowInsetsListener;
import androidx.core.view.ViewCompat;
import androidx.core.view.WindowInsetsCompat;
import com.google.androidgamesdk.gametextinput.GameTextInput;
import com.google.androidgamesdk.gametextinput.InputConnection;
import com.google.androidgamesdk.gametextinput.Listener;
import com.google.androidgamesdk.gametextinput.Settings;
import com.google.androidgamesdk.gametextinput.State;
import dalvik.system.BaseDexClassLoader;
import java.io.File;

public class GameActivity extends AppCompatActivity implements SurfaceHolder.Callback2, Listener,
                                                               OnApplyWindowInsetsListener,
                                                               OnGlobalLayoutListener {
    private static final String LOG_TAG = "GameActivity";

    private static final String DEFAULT_NATIVE_LIB_NAME = "main";

    /**
     * Optional meta-that can be in the manifest for this component, specifying
     * the name of the native shared library to load.  If not specified,
     * {@link #DEFAULT_NATIVE_LIB_NAME} is used.
     */
    public static final String META_DATA_LIB_NAME = "android.app.lib_name";

    private static final String KEY_NATIVE_SAVED_STATE = "android:native_state";

    protected int contentViewId;

    private EditorInfo imeEditorInfo;

    private boolean softwareKeyboardVisible = false;

    /**
     * The SurfaceView used by default for displaying the game and getting a text input.
     * You can override its creation in `onCreateSurfaceView`.
     * This can be null, usually if you override `onCreateSurfaceView` to render on the whole
     * activity window.
     */
    protected InputEnabledSurfaceView mSurfaceView;

    protected boolean processMotionEvent(MotionEvent event) {
        if (isNativeDestroyed()) {
            return false;
        }
        int action = (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) ? event.getActionButton() : 0;
        int cls = (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) ? event.getClassification() : 0;

        return onTouchEventNative(nativeHandle, event, event.getPointerCount(),
                event.getHistorySize(), event.getDeviceId(), event.getSource(), event.getAction(),
                event.getEventTime(), event.getDownTime(), event.getFlags(), event.getMetaState(),
                action, event.getButtonState(), cls, event.getEdgeFlags(), event.getXPrecision(),
                event.getYPrecision());
    }

    @Override
    public boolean onKeyUp(final int keyCode, KeyEvent event) {
        if (isNativeDestroyed()) {
            return false;
        }
        if (onKeyUpNative(nativeHandle, event)) {
            return true;
        } else {
            return super.onKeyUp(keyCode, event);
        }
    }

    @Override
    public boolean onKeyDown(final int keyCode, KeyEvent event) {
        if (isNativeDestroyed()) {
            return false;
        }
        if (onKeyDownNative(nativeHandle, event)) {
            return true;
        } else {
            return super.onKeyDown(keyCode, event);
        }
    }

    /**
     * Sends a KEYCODE_BACK down and up event pair to native code. Returns true if native code
     * consumed the down event.
     */
    private boolean sendBackKeyToNative() {
        long now = SystemClock.uptimeMillis();
        KeyEvent down = new KeyEvent(now, now, KeyEvent.ACTION_DOWN, KeyEvent.KEYCODE_BACK, 0, 0,
                KeyCharacterMap.VIRTUAL_KEYBOARD, 0, 0, InputDevice.SOURCE_KEYBOARD);
        if (!onKeyDownNative(nativeHandle, down)) {
            return false;
        }
        onKeyUpNative(nativeHandle, KeyEvent.changeAction(down, KeyEvent.ACTION_UP));
        return true;
    }

    /**
     * Handles a back gesture or back press when predictive back is enabled (API 33+ with
     * enableOnBackInvokedCallback, or targetSdk 36 on Android 16). The system then does not
     * dispatch KEYCODE_BACK to onKeyDown and onKeyUp, so native code gets a synthesized
     * KEYCODE_BACK down and up pair. If native code does not consume the down event, the default
     * back behavior runs.
     */
    private void onBackInvoked() {
        if (isNativeDestroyed() || !sendBackKeyToNative()) {
            onBackPressed();
        }
    }

    // Called when the IME has changed the input
    @Override
    public void stateChanged(State newState, boolean dismissed) {
        if (isNativeDestroyed()) {
            return;
        }
        onTextInputEventNative(nativeHandle, newState);
    }

    @Override
    public void onGlobalLayout() {
        if (isNativeDestroyed() || mSurfaceView == null) {
            return;
        }
        mSurfaceView.getLocationInWindow(mLocation);
        int w = mSurfaceView.getWidth();
        int h = mSurfaceView.getHeight();

        if (mLocation[0] != mLastContentX || mLocation[1] != mLastContentY || w != mLastContentWidth
                || h != mLastContentHeight) {
            mLastContentX = mLocation[0];
            mLastContentY = mLocation[1];
            mLastContentWidth = w;
            mLastContentHeight = h;

            onContentRectChangedNative(nativeHandle, mLastContentX, mLastContentY,
                    mLastContentWidth, mLastContentHeight);
        }
    }

    // Called when we want to set the input state, e.g. before first showing the IME
    public void setTextInputState(State s) {
        if (mSurfaceView == null)
            return;

        if (mSurfaceView.mInputConnection == null)
            Log.w(LOG_TAG, "No input connection has been set yet");
        else
            mSurfaceView.mInputConnection.setState(s);
    }

    /*
     *   Android can create new activity before completely destroying previous one:
     *   ActivityA->onPause
     *   ActivityB->onCreate
     *   ActivityB->onResume
     *   ActivityA->onStop
     *   ActivityA->onDestroy
     *
     *   This can be reproduced as calling Finish for activity A and quickly launch the same app.
     *
     *   Current implementation assumes native code should be only one per process.
     */
    static private GameActivity nativeHandleOwner = null;
    static private long nativeHandle = 0;

    // Reusable UI-thread scratch buffers to avoid per-event allocations during JNI packing.
    // Re-entering onTouchEventNative from a native onTouchEvent callback on the main thread is
    // safe because C++ copies all packed array regions before invoking the callback.
    private static final class MotionEventScratch {
        final MotionEvent.PointerCoords coords = new MotionEvent.PointerCoords();
        int[] ints = new int[0];
        float[] floats = new float[0];
        long[] histTimes = new long[0];

        void ensureCapacity(int needInts, int needFloats, int needHistTimes) {
            if (needInts > ints.length) {
                ints = new int[Math.max(needInts, 16)];
            }
            if (needFloats > floats.length) {
                int grown = (floats.length > Integer.MAX_VALUE / 2)
                        ? Integer.MAX_VALUE
                        : Math.max(floats.length * 2, 256);
                floats = new float[Math.max(needFloats, grown)];
            }
            if (needHistTimes > histTimes.length) {
                int grown = (histTimes.length > Integer.MAX_VALUE / 2)
                        ? Integer.MAX_VALUE
                        : Math.max(histTimes.length * 2, 16);
                histTimes = new long[Math.max(needHistTimes, grown)];
            }
        }
    }

    private static MotionEventScratch sMainThreadMotionScratch = null;

    private static MotionEventScratch obtainMotionEventScratch() {
        if (Looper.myLooper() == Looper.getMainLooper()) {
            if (sMainThreadMotionScratch == null) {
                sMainThreadMotionScratch = new MotionEventScratch();
            }
            return sMainThreadMotionScratch;
        }
        return new MotionEventScratch();
    }

    private static float readAxisFromPointerCoords(MotionEvent.PointerCoords coords, int axis) {
        switch (axis) {
            case MotionEvent.AXIS_X:
                return coords.x;
            case MotionEvent.AXIS_Y:
                return coords.y;
            case MotionEvent.AXIS_PRESSURE:
                return coords.pressure;
            case MotionEvent.AXIS_SIZE:
                return coords.size;
            case MotionEvent.AXIS_TOUCH_MAJOR:
                return coords.touchMajor;
            case MotionEvent.AXIS_TOUCH_MINOR:
                return coords.touchMinor;
            case MotionEvent.AXIS_TOOL_MAJOR:
                return coords.toolMajor;
            case MotionEvent.AXIS_TOOL_MINOR:
                return coords.toolMinor;
            case MotionEvent.AXIS_ORIENTATION:
                return coords.orientation;
            default:
                return coords.getAxisValue(axis);
        }
    }

    /**
     * Packs pointer IDs, tool types, raw coordinates, active axis values, and historical samples
     * into pre-allocated arrays before crossing JNI.
     */
    static void extractMotionEventData(MotionEvent event, int pointerCount, int historySize,
            long activeAxesMask, int[] outInts, float[] outFloats, long[] outHistTimes) {
        extractMotionEventData(event, pointerCount, historySize, activeAxesMask,
                obtainMotionEventScratch().coords, outInts, outFloats, outHistTimes);
    }

    private static void extractMotionEventData(MotionEvent event, int pointerCount, int historySize,
            long activeAxesMask, MotionEvent.PointerCoords coords, int[] outInts, float[] outFloats,
            long[] outHistTimes) {
        final boolean hasRawXY = Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q;
        int intIdx = 0;
        int floatIdx = 0;
        for (int i = 0; i < pointerCount; ++i) {
            outInts[intIdx++] = event.getPointerId(i);
            outInts[intIdx++] = event.getToolType(i);
            outFloats[floatIdx++] = hasRawXY ? event.getRawX(i) : 0f;
            outFloats[floatIdx++] = hasRawXY ? event.getRawY(i) : 0f;
            if (activeAxesMask != 0L) {
                event.getPointerCoords(i, coords);
                long mask = activeAxesMask;
                while (mask != 0L) {
                    int axis = Long.numberOfTrailingZeros(mask);
                    mask &= mask - 1L;
                    outFloats[floatIdx++] = readAxisFromPointerCoords(coords, axis);
                }
            }
        }
        for (int h = 0; h < historySize; ++h) {
            outHistTimes[h] = event.getHistoricalEventTime(h);
            if (activeAxesMask != 0L) {
                for (int i = 0; i < pointerCount; ++i) {
                    event.getHistoricalPointerCoords(i, h, coords);
                    long mask = activeAxesMask;
                    while (mask != 0L) {
                        int axis = Long.numberOfTrailingZeros(mask);
                        mask &= mask - 1L;
                        outFloats[floatIdx++] = readAxisFromPointerCoords(coords, axis);
                    }
                }
            }
        }
    }

    private SurfaceHolder mCurSurfaceHolder;

    protected final int[] mLocation = new int[2];
    protected int mLastContentX;
    protected int mLastContentY;
    protected int mLastContentWidth;
    protected int mLastContentHeight;

    protected native long initializeNativeCode(String internalDataPath, String obbPath,
            String externalDataPath, AssetManager assetMgr, byte[] savedState,
            Configuration config);

    protected native String getDlError();

    protected native void terminateNativeCode(long handle);

    protected native void onStartNative(long handle);

    protected native void onResumeNative(long handle);

    protected native byte[] onSaveInstanceStateNative(long handle);

    protected native void onPauseNative(long handle);

    protected native void onStopNative(long handle);

    protected native void onConfigurationChangedNative(long handle, Configuration newConfig);

    protected native void onTrimMemoryNative(long handle, int level);

    protected native void onWindowFocusChangedNative(long handle, boolean focused);

    protected native void onSurfaceCreatedNative(long handle, Surface surface);

    protected native void onSurfaceChangedNative(
            long handle, Surface surface, int format, int width, int height);

    protected native void onSurfaceRedrawNeededNative(long handle, Surface surface);

    protected native void onSurfaceDestroyedNative(long handle);

    protected boolean onTouchEventNative(long handle, MotionEvent motionEvent, int pointerCount,
            int historySize, int deviceId, int source, int action, long eventTime, long downTime,
            int flags, int metaState, int actionButton, int buttonState, int classification,
            int edgeFlags, float precisionX, float precisionY) {
        if (handle == 0) {
            return false;
        }
        final int packedPointerCount = (motionEvent != null)
                ? Math.max(0, Math.min(pointerCount, motionEvent.getPointerCount()))
                : 0;
        final int packedHistorySize = (packedPointerCount > 0)
                ? Math.max(0, Math.min(historySize, motionEvent.getHistorySize()))
                : 0;
        if (packedPointerCount == 0) {
            return onBatchedTouchEventNative(handle, 0, 0, deviceId, source, action, eventTime,
                    downTime, flags, metaState, actionButton, buttonState, classification,
                    edgeFlags, precisionX, precisionY, 0L, null, null, null);
        }
        final long activeAxesMask = getActiveAxesMaskNative(source);
        final int activeAxisCount = Long.bitCount(activeAxesMask);
        final long needIntsLong = (long) packedPointerCount * 2L;
        final long currentFloatsLong = (long) packedPointerCount * (2L + activeAxisCount);
        final long histSamplesLong = (long) packedHistorySize * packedPointerCount;
        if (needIntsLong > Integer.MAX_VALUE || currentFloatsLong > Integer.MAX_VALUE
                || (activeAxisCount > 0
                        && histSamplesLong
                                > (Integer.MAX_VALUE - currentFloatsLong) / activeAxisCount)) {
            Log.e(LOG_TAG,
                    "MotionEvent packed buffer size overflow (pointers=" + packedPointerCount
                            + ", history=" + packedHistorySize + ", axes=" + activeAxisCount
                            + ")");
            return false;
        }
        final int needFloats = (int) (currentFloatsLong + histSamplesLong * activeAxisCount);
        final MotionEventScratch scratch = obtainMotionEventScratch();
        scratch.ensureCapacity((int) needIntsLong, needFloats, packedHistorySize);
        final long[] histTimes = packedHistorySize > 0 ? scratch.histTimes : null;
        extractMotionEventData(motionEvent, packedPointerCount, packedHistorySize, activeAxesMask,
                scratch.coords, scratch.ints, scratch.floats, histTimes);
        return onBatchedTouchEventNative(handle, packedPointerCount, packedHistorySize, deviceId,
                source, action, eventTime, downTime, flags, metaState, actionButton, buttonState,
                classification, edgeFlags, precisionX, precisionY, activeAxesMask, scratch.ints,
                scratch.floats, histTimes);
    }

    native long getActiveAxesMaskNative(int source);

    native boolean onBatchedTouchEventNative(long handle, int packedPointerCount, int historySize,
            int deviceId, int source, int action, long eventTime, long downTime, int flags,
            int metaState, int actionButton, int buttonState, int classification, int edgeFlags,
            float precisionX, float precisionY, long activeAxesMask, int[] packedInts,
            float[] packedFloats, long[] packedHistTimes);

    protected native boolean onKeyDownNative(long handle, KeyEvent keyEvent);

    protected native boolean onKeyUpNative(long handle, KeyEvent keyEvent);

    protected native void onTextInputEventNative(long handle, State softKeyboardEvent);

    protected native void setInputConnectionNative(long handle, InputConnection c);

    protected native void onWindowInsetsChangedNative(long handle);

    protected native void onContentRectChangedNative(long handle, int x, int y, int w, int h);

    protected native void onSoftwareKeyboardVisibilityChangedNative(long handle, boolean visible);

    protected native void onEditorActionNative(long handle, int action);

    /**
     * Get the pointer to the C `GameActivity` struct associated to this activity.
     * @return the pointer to the C `GameActivity` struct associated to this activity or 0 if there
     *         is
     *     none.
     */
    public long getGameActivityNativeHandle() {
        if (isNativeDestroyed()) {
            return 0;
        }
        return nativeHandle;
    }

    /**
     * Called to create the SurfaceView when the game will be rendered. It should be stored in
     * the mSurfaceView field, and its ID in contentViewId (if applicable).
     *
     * You can also redefine this to not create a SurfaceView at all,
     * and call `getWindow().takeSurface(this);` instead if you want to render on the whole activity
     * window.
     */
    protected InputEnabledSurfaceView createSurfaceView() {
        return new InputEnabledSurfaceView(this);
    }

    /**
     * You can override this function if you want to customize its behaviour,
     * but if you only want to substitute the default surface view with your derived class,
     * override createSurfaceView() instead.
     */
    protected void onCreateSurfaceView() {
        mSurfaceView = createSurfaceView();

        if (mSurfaceView == null) {
            return;
        }

        FrameLayout frameLayout = new FrameLayout(this);
        contentViewId = ViewCompat.generateViewId();
        frameLayout.setId(contentViewId);
        frameLayout.addView(mSurfaceView);

        setContentView(frameLayout);

        mSurfaceView.getHolder().addCallback(
                this); // Register as a callback for the rendering of the surface, so that we can
                       // pass this surface to the native code

        // Note that in order for system window inset changes to be useful, the activity must call
        // WindowCompat.setDecorFitsSystemWindows(getWindow(), false);
        // Otherwise, the view will always be inside any system windows.

        // Listen for insets changes
        ViewCompat.setOnApplyWindowInsetsListener(mSurfaceView, this);
    }

    /**
     * Called to set up the window after the SurfaceView is created. Override this if you want to
     * change the Format (default is `PixelFormat.RGB_565`) or the Soft Input Mode (default is
     * `WindowManager.LayoutParams.SOFT_INPUT_STATE_UNSPECIFIED |
     * WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE`).
     */
    protected void onSetUpWindow() {
        getWindow().setFormat(PixelFormat.RGB_565);
        getWindow().setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_STATE_UNSPECIFIED
                | WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE);
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        onCreateSurfaceView();

        if (mSurfaceView != null) {
            mSurfaceView.getViewTreeObserver().addOnGlobalLayoutListener(this);
        }

        onSetUpWindow();

        String libname = new String(DEFAULT_NATIVE_LIB_NAME);
        ActivityInfo ai;
        try {
            ai = getPackageManager().getActivityInfo(
                    getIntent().getComponent(), PackageManager.GET_META_DATA);
            if (ai.metaData != null) {
                String ln = ai.metaData.getString(META_DATA_LIB_NAME);
                if (ln != null)
                    libname = ln;
            }
        } catch (PackageManager.NameNotFoundException e) {
            throw new RuntimeException("Error getting activity info", e);
        }

        String fullLibname = "lib" + libname + ".so";
        Log.i(LOG_TAG, "Looking for library " + fullLibname);

        BaseDexClassLoader classLoader = (BaseDexClassLoader) getClassLoader();
        String path = classLoader.findLibrary(libname);

        if (path != null) {
            Log.i(LOG_TAG, "Found library " + fullLibname + ". Loading...");

            // Load the native library so that native functions are registered, even if GameActivity
            // is not sub-classing a Java activity that uses System.loadLibrary(<libname>).
            System.loadLibrary(libname);
        } else if (!libname.equals(DEFAULT_NATIVE_LIB_NAME)) {
            throw new IllegalArgumentException("unable to find native library " + fullLibname
                    + " using classloader: " + classLoader.toString());
        } else {
            // Assume the application already loads the library explicitly.
            Log.i(LOG_TAG,
                    "Application should have loaded the native library " + fullLibname
                            + " explicitly by now. ");
        }

        byte[] nativeSavedState = savedInstanceState != null
                ? savedInstanceState.getByteArray(KEY_NATIVE_SAVED_STATE)
                : null;
        File extDir = null;
        File[] extPaths = getExternalFilesDirs(null);
        if (extPaths != null && extPaths.length > 0) {
            extDir = extPaths[0];
        }

        if (nativeHandle != 0) {
            // Terminate native code if it is still active in another Activity of the same process.
            final long staleHandle = nativeHandle;
            final GameActivity previousOwner = nativeHandleOwner;
            nativeHandle = 0;
            nativeHandleOwner = null;
            if (previousOwner != null && previousOwner.mCurSurfaceHolder != null) {
                previousOwner.mCurSurfaceHolder = null;
                onSurfaceDestroyedNative(staleHandle);
            }
            terminateNativeCode(staleHandle);
        }
        long newHandle = initializeNativeCode(getAbsolutePath(getFilesDir()),
                getAbsolutePath(getObbDir()), getAbsolutePath(extDir), getAssets(),
                nativeSavedState, getResources().getConfiguration());

        if (newHandle == 0) {
            throw new UnsatisfiedLinkError(
                    "Unable to initialize native code \"" + path + "\": " + getDlError());
        }
        nativeHandle = newHandle;
        nativeHandleOwner = this;

        if (mSurfaceView != null) {
            // Set up the input connection
            setInputConnectionNative(nativeHandle, mSurfaceView.mInputConnection);

            if (VERSION.SDK_INT >= VERSION_CODES.O) {
                mSurfaceView.setOnCapturedPointerListener(new View.OnCapturedPointerListener() {
                    @Override
                    public boolean onCapturedPointer(View v, MotionEvent event) {
                        if (processMotionEvent(event)) {
                            return true;
                        }
                        return false;
                    }
                });
            }

            mSurfaceView.setOnGenericMotionListener(new View.OnGenericMotionListener() {
                @Override
                public boolean onGenericMotion(View v, MotionEvent event) {
                    if (processMotionEvent(event)) {
                        return true;
                    }
                    return false;
                }
            });

            mSurfaceView.setOnTouchListener(new View.OnTouchListener() {
                @Override
                public boolean onTouch(View v, MotionEvent event) {
                    if (processMotionEvent(event)) {
                        return true;
                    }
                    return false;
                }
            });
        }

        super.onCreate(savedInstanceState);

        if (VERSION.SDK_INT >= VERSION_CODES.TIRAMISU) {
            getOnBackInvokedDispatcher().registerOnBackInvokedCallback(
                    OnBackInvokedDispatcher.PRIORITY_DEFAULT, this::onBackInvoked);
        }
    }

    private static String getAbsolutePath(File file) {
        return (file != null) ? file.getAbsolutePath() : null;
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        if (isNativeDestroyed()) {
            return;
        }
        final long handle = nativeHandle;
        final SurfaceHolder surfaceHolder = mCurSurfaceHolder;
        nativeHandleOwner = null;
        nativeHandle = 0;
        mCurSurfaceHolder = null;
        if (surfaceHolder != null) {
            onSurfaceDestroyedNative(handle);
        }

        terminateNativeCode(handle);
    }

    @Override
    protected void onPause() {
        super.onPause();
        if (isNativeDestroyed()) {
            return;
        }
        onPauseNative(nativeHandle);
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (isNativeDestroyed()) {
            return;
        }
        onResumeNative(nativeHandle);
    }

    @Override
    protected void onSaveInstanceState(Bundle outState) {
        super.onSaveInstanceState(outState);
        if (isNativeDestroyed()) {
            return;
        }
        byte[] state = onSaveInstanceStateNative(nativeHandle);
        if (state != null) {
            outState.putByteArray(KEY_NATIVE_SAVED_STATE, state);
        }
    }

    @Override
    protected void onStart() {
        super.onStart();
        if (isNativeDestroyed()) {
            return;
        }
        onStartNative(nativeHandle);
    }

    @Override
    protected void onStop() {
        super.onStop();
        if (isNativeDestroyed()) {
            return;
        }
        onStopNative(nativeHandle);
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        if (isNativeDestroyed()) {
            return;
        }
        onConfigurationChangedNative(nativeHandle, newConfig);
    }

    @Override
    public void onTrimMemory(int level) {
        super.onTrimMemory(level);
        if (isNativeDestroyed()) {
            return;
        }
        onTrimMemoryNative(nativeHandle, level);
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (isNativeDestroyed()) {
            return;
        }
        onWindowFocusChangedNative(nativeHandle, hasFocus);
        if (hasFocus && mSurfaceView != null) {
            mSurfaceView.setFocusableInTouchMode(true);
            mSurfaceView.requestFocus();
        }
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        if (isNativeDestroyed()) {
            return;
        }
        mCurSurfaceHolder = holder;
        onSurfaceCreatedNative(nativeHandle, holder.getSurface());
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        if (isNativeDestroyed()) {
            return;
        }
        mCurSurfaceHolder = holder;
        onSurfaceChangedNative(nativeHandle, holder.getSurface(), format, width, height);
    }

    @Override
    public void surfaceRedrawNeeded(SurfaceHolder holder) {
        if (isNativeDestroyed()) {
            return;
        }
        mCurSurfaceHolder = holder;
        onSurfaceRedrawNeededNative(nativeHandle, holder.getSurface());
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        if (isNativeDestroyed()) {
            return;
        }
        mCurSurfaceHolder = null;
        onSurfaceDestroyedNative(nativeHandle);
    }

    @Keep
    void setWindowFlags(int flags, int mask) {
        getWindow().setFlags(flags, mask);
    }

    void setWindowFormat(int format) {
        getWindow().setFormat(format);
    }

    @Override
    public WindowInsetsCompat onApplyWindowInsets(View v, WindowInsetsCompat insets) {
        if (isNativeDestroyed()) {
            return insets;
        }
        this.onImeInsetsChanged(insets.getInsets(WindowInsetsCompat.Type.ime()));
        boolean keyboardVisible = isSoftwareKeyboardVisible(insets);
        if (keyboardVisible != softwareKeyboardVisible) {
            softwareKeyboardVisible = keyboardVisible;
            onSoftwareKeyboardVisibilityChanged(keyboardVisible);
        }
        onWindowInsetsChangedNative(nativeHandle);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.KITKAT_WATCH) {
            // Pass through to the view - we don't want to handle the insets, just observe them.
            v.onApplyWindowInsets(insets.toWindowInsets());
        }
        return insets;
    }

    @Keep
    public Insets getWindowInsets(int type) {
        if (mSurfaceView == null)
            return null;
        WindowInsetsCompat allInsets = ViewCompat.getRootWindowInsets(mSurfaceView);
        if (allInsets == null)
            return null;
        Insets insets = allInsets.getInsets(type);
        if (insets == Insets.NONE)
            return null;
        else
            return insets;
    }

    @Keep
    public Insets getWaterfallInsets() {
        if (mSurfaceView == null)
            return null;
        WindowInsetsCompat insets = ViewCompat.getRootWindowInsets(mSurfaceView);
        if (insets == null)
            return null;
        DisplayCutoutCompat cutout = insets.getDisplayCutout();
        if (cutout != null)
            return cutout.getWaterfallInsets();
        else
            return null;
    }

    // From the text input Listener.
    // Do nothing as we already handle inset events above.
    @Override
    public void onImeInsetsChanged(Insets insets) {
        Log.v(LOG_TAG, "onImeInsetsChanged from Text Listener");
    }

    // From the text input Listener.
    @Override
    public void onSoftwareKeyboardVisibilityChanged(boolean visible) {
        if (isNativeDestroyed()) {
            return;
        }
        onSoftwareKeyboardVisibilityChangedNative(nativeHandle, visible);
    }

    // From the text input Listener.
    // Called when editor action is performed.
    @Override
    public void onEditorAction(int action) {
        if (isNativeDestroyed()) {
            return;
        }
        onEditorActionNative(nativeHandle, action);
    }

    /**
     * Get the EditorInfo structure used to initialize the IME when it is requested.
     * The default is to forward key requests to the app (InputType.TYPE_NULL) and to
     * have no action button (IME_ACTION_NONE).
     * See https://developer.android.com/reference/android/view/inputmethod/EditorInfo.
     */
    public EditorInfo getImeEditorInfo() {
        if (imeEditorInfo == null) {
            imeEditorInfo = new EditorInfo();
            // Provide safe defaults here.
            imeEditorInfo.inputType = InputType.TYPE_CLASS_TEXT;
            imeEditorInfo.actionId = IME_ACTION_DONE;
            imeEditorInfo.imeOptions = IME_ACTION_DONE | IME_FLAG_NO_FULLSCREEN;
        }
        return imeEditorInfo;
    }

    /**
     * Set the EditorInfo structure used to initialize the IME when it is requested.
     * Set the inputType and actionId in order to customize how the IME behaves.
     * See https://developer.android.com/reference/android/view/inputmethod/EditorInfo.
     */
    @Keep
    public void setImeEditorInfo(EditorInfo info) {
        imeEditorInfo = info;
        if (mSurfaceView != null && mSurfaceView.mInputConnection != null) {
            mSurfaceView.mInputConnection.setEditorInfo(info);
        }
    }

    /**
     * Set the inpuType and actionId fields of the EditorInfo structure used to
     * initialize the IME when it is requested.
     * This is called from the native side by GameActivity_setImeEditorInfo.
     * See https://developer.android.com/reference/android/view/inputmethod/EditorInfo.
     */
    @Keep
    public void setImeEditorInfoFields(int inputType, int actionId, int imeOptions) {
        if (mSurfaceView == null || mSurfaceView.mInputConnection == null)
            return;

        EditorInfo info = getImeEditorInfo();
        info.inputType = inputType;
        info.actionId = actionId;
        info.imeOptions = imeOptions;
        mSurfaceView.mInputConnection.setEditorInfo(info);
    }

    protected class InputEnabledSurfaceView extends SurfaceView {
        public InputEnabledSurfaceView(GameActivity context) {
            super(context);
            EditorInfo editorInfo = context.getImeEditorInfo();
            mInputConnection = new InputConnection(context, this,
                    new Settings(editorInfo,
                            // Handle key events for InputType.TYPE_NULL:
                            /*forwardKeyEvents=*/editorInfo.inputType == InputType.TYPE_NULL))
                                       .setListener(context);
        }

        InputConnection mInputConnection;

        @Override
        public InputConnection onCreateInputConnection(EditorInfo outAttrs) {
            if (!mInputConnection.getSoftKeyboardActive()) {
                return null;
            }
            if (outAttrs != null) {
                GameTextInput.copyEditorInfo(mInputConnection.getEditorInfo(), outAttrs);
            }
            return mInputConnection;
        }

        public EditorInfo getEditorInfo() {
            return mInputConnection.getEditorInfo();
        }

        public void setEditorInfo(EditorInfo e) {
            mInputConnection.setEditorInfo(e);
        }
    }

    private boolean isSoftwareKeyboardVisible(WindowInsetsCompat insets) {
        if (insets == null) {
            return false;
        }

        return insets.isVisible(WindowInsetsCompat.Type.ime());
    }

    private boolean isNativeDestroyed() {
        return nativeHandleOwner != this;
    }
}
