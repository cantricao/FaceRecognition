package com.example.detectionexample.wear.screens

import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.wear.compose.foundation.lazy.TransformingLazyColumn
import androidx.wear.compose.foundation.lazy.TransformingLazyColumnDefaults
import androidx.wear.compose.foundation.lazy.rememberTransformingLazyColumnState
import androidx.wear.compose.foundation.rotary.RotaryScrollableDefaults
import androidx.wear.compose.material3.AppCard
import androidx.wear.compose.material3.Button
import androidx.wear.compose.material3.ButtonDefaults
import androidx.wear.compose.material3.EdgeButton
import androidx.wear.compose.material3.ListHeader
import androidx.wear.compose.material3.ListHeaderDefaults
import androidx.wear.compose.material3.MaterialTheme
import androidx.wear.compose.material3.ScreenScaffold
import androidx.wear.compose.material3.SurfaceTransformation
import androidx.wear.compose.material3.Text
import androidx.wear.compose.material3.lazy.rememberTransformationSpec
import androidx.wear.compose.material3.lazy.transformedHeight
import com.example.detectionexample.wear.ai.WearFirebaseAiManager
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.launch

@Composable
fun WearGeminiAiScreen(
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val context = LocalContext.current
    val aiManager = remember(context) { WearFirebaseAiManager(context.applicationContext) }
    val columnState = rememberTransformingLazyColumnState()
    val transformationSpec = rememberTransformationSpec()
    val scope = rememberCoroutineScope()

    var summaryText by remember {
        mutableStateOf(
            if (aiManager.isConfigured()) {
                "Tap Generate for a live Gemini summary."
            } else {
                WearFirebaseAiManager.UNCONFIGURED_MESSAGE
            }
        )
    }
    var isLoading by remember { mutableStateOf(false) }

    ScreenScaffold(
        scrollState = columnState,
        edgeButton = {
            EdgeButton(onClick = onBack) {
                Text("Back", style = MaterialTheme.typography.labelMedium)
            }
        },
        modifier = modifier,
    ) { contentPadding ->
        TransformingLazyColumn(
            state = columnState,
            contentPadding = contentPadding,
            flingBehavior = TransformingLazyColumnDefaults.snapFlingBehavior(columnState),
            rotaryScrollableBehavior = RotaryScrollableDefaults.snapBehavior(columnState),
            modifier = Modifier.fillMaxSize(),
        ) {
            item {
                ListHeader(
                    modifier = Modifier
                        .fillMaxWidth()
                        .transformedHeight(this, transformationSpec)
                        .minimumVerticalContentPadding(ListHeaderDefaults.minimumTopListContentPadding),
                    transformation = SurfaceTransformation(transformationSpec),
                ) {
                    Text(
                        text = "Gemini AI",
                        style = MaterialTheme.typography.titleMedium,
                    )
                }
            }

            item {
                AppCard(
                    onClick = {},
                    appName = {
                        Text(
                        WearFirebaseAiManager.DEFAULT_MODEL,
                        style = MaterialTheme.typography.labelSmall
                    )
                    },
                    title = {
                        Text(
                        if (isLoading) "Streaming..." else "Biometric Tip",
                        style = MaterialTheme.typography.titleSmall
                    )
                    },
                    time = { Text("Live", style = MaterialTheme.typography.labelSmall) },
                    modifier = Modifier
                        .fillMaxWidth()
                        .transformedHeight(this, transformationSpec)
                        .minimumVerticalContentPadding(ButtonDefaults.minimumVerticalListContentPadding),
                    transformation = SurfaceTransformation(transformationSpec),
                ) {
                    Text(
                        text = summaryText,
                        style = MaterialTheme.typography.bodySmall,
                    )
                }
            }

            item {
                Button(
                    onClick = {
                        if (isLoading) return@Button
                        isLoading = true
                        summaryText = ""
                        scope.launch {
                            val builder = StringBuilder()
                            try {
                                aiManager.streamSecuritySummary(enrolledCount = 4).collect { chunk ->
                                    builder.append(chunk)
                                    summaryText = builder.toString()
                                }
                            } catch (e: CancellationException) {
                                throw e
                            } catch (e: Exception) {
                                summaryText = e.localizedMessage ?: "Gemini request failed."
                            } finally {
                                isLoading = false
                            }
                        }
                    },
                    enabled = !isLoading,
                    label = { Text(if (isLoading) "Loading..." else "Generate Tip") },
                    modifier = Modifier
                        .fillMaxWidth()
                        .transformedHeight(this, transformationSpec)
                        .minimumVerticalContentPadding(ButtonDefaults.minimumVerticalListContentPadding),
                    transformation = SurfaceTransformation(transformationSpec),
                )
            }
        }
    }
}
