package com.example.detectionexample.data.appsearch

import androidx.appsearch.annotation.Document
import androidx.appsearch.app.AppSearchSchema
import androidx.appsearch.app.EmbeddingVector

/**
 * AndroidX AppSearch document storing face metadata and embedding vectors
 * indexed for on-device semantic cosine similarity search.
 */
@Document
data class PersonAppSearchDocument(
    @Document.Namespace
    val namespace: String = NAMESPACE,
    @Document.Id
    val id: String,
    @Document.StringProperty(
        indexingType = AppSearchSchema.StringPropertyConfig.INDEXING_TYPE_PREFIXES
    )
    val name: String,
    @Document.LongProperty
    val score: Long,
    @Document.LongProperty
    val timeStamp: Long,
    @Document.EmbeddingProperty(
        indexingType = AppSearchSchema.EmbeddingPropertyConfig.INDEXING_TYPE_SIMILARITY
    )
    val embedding: EmbeddingVector
) {
    companion object {
        const val NAMESPACE = "registered_faces"
        const val MODEL_SIGNATURE = "mobile_face_net_v1"
    }
}
